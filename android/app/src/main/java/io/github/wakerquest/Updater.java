package io.github.wakerquest;

import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.ContentProvider;
import android.content.ContentValues;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageInfo;
import android.content.pm.PackageInstaller;
import android.content.pm.PackageManager;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.Build;
import android.os.ParcelFileDescriptor;
import android.provider.OpenableColumns;
import android.provider.Settings;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.net.UnknownHostException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

// The settings panel's update (Acerca de: android/xr/wq_panel.cpp, through wq_xr.cpp hostInfo and
// hostUpdateStep and WakerQuestActivity). Nothing happens on its own: each step is a press in the panel.
//  1. check: GitHub's releases of the project (api.github.com, no account, nothing of the player sent: only a
//     generic User-Agent); the newest published one (not a draft nor a prerelease) with an .apk asset, its tag
//     compared with this APK's versionName (compareVersions).
//  2. download: that asset into the app's own cache (getExternalCacheDir: no permission), its progress shown;
//     then checked: its size as GitHub gave it, and the archive's package (io.github.wakerquest) and versionCode
//     (over the installed one: the final word, whatever the tags say). Anything wrong: deleted, and said.
//  3. install: without "install unknown apps" for this app, its page in the system settings is opened (the
//     panel says what to turn on, then Instalar again); with it, a PackageInstaller session with the APK,
//     whose confirmation (the system's own dialog) is started when the installer asks for it (InstallResult).
//     If the session cannot be made, ACTION_INSTALL_PACKAGE with the file through ApkProvider instead.
// The state, for the panel (one line, fields after tabs):
//   "" none yet; "busy"; "latest\t<local>\t<published>"; "new\t<published>\t<local>"; "none" (no release with
//   an APK); "error\t<why>" (the check failed); "download\t<percent>\t<version>"; "dlerror\t<why>";
//   "bad\t<why>" (the APK does not fit: size, package, version, unreadable); "ready\t<version>";
//   "permission" (unknown apps not allowed: the settings opened); "installing"; "insterror\t<why>".
final class Updater {
    private static final String TAG = "WakerQuest";
    private static final String REPO = "Trastorillo/wakerquest";
    private static final String RELEASES_URL = "https://api.github.com/repos/" + REPO + "/releases?per_page=30";
    private static final String USER_AGENT = "WakerQuest-updater";
    static final String APK_NAME = "update.apk";

    private static volatile String status = "";
    private static volatile boolean running;
    // the release offered by the last check
    private static volatile String offerUrl, offerVersion;
    private static volatile long offerSize;

    private Updater() {}

    static String status() {
        return status;
    }

    private static void set(String s) {
        status = s;
        Log.i(TAG, "update: " + s.replace('\t', ' '));
    }

    // The update's folder in the app's own cache (its files go with the app).
    static File apkFile(Context c) {
        File dir = c.getExternalCacheDir() != null ? c.getExternalCacheDir() : c.getCacheDir();
        return new File(new File(dir, "update"), APK_NAME);
    }

    // A download left by an earlier run (installed or not): not kept.
    static void cleanUp(Context c) {
        File f = apkFile(c);
        if (f.isFile() && !f.delete()) {
            Log.w(TAG, "update: could not delete " + f);
        }
    }

    static long installedCode(Context c) {
        try {
            PackageInfo pi = c.getPackageManager().getPackageInfo(c.getPackageName(), 0);
            return Build.VERSION.SDK_INT >= 28 ? pi.getLongVersionCode() : pi.versionCode;
        } catch (PackageManager.NameNotFoundException e) {
            return Long.MAX_VALUE;
        }
    }

    private static boolean start(String what, Runnable r) {
        synchronized (Updater.class) {
            if (running) {
                return false;
            }
            running = true;
        }
        Thread t = new Thread(() -> {
            try {
                r.run();
            } finally {
                running = false;
            }
        }, "wq-update-" + what);
        t.setDaemon(true);
        t.start();
        return true;
    }

    // ---- 1. the check -------------------------------------------------------------------------------------

    static void check(Context app, String local) {
        start("check", () -> {
            set("busy");
            String s;
            try {
                JSONArray rels = new JSONArray(new String(get(RELEASES_URL, "application/vnd.github+json"),
                                                          StandardCharsets.UTF_8));
                JSONObject best = null;
                String bestApk = null, bestAt = "";
                long bestSize = 0;
                for (int i = 0; i < rels.length(); i++) {
                    JSONObject r = rels.getJSONObject(i);
                    if (r.optBoolean("draft") || r.optBoolean("prerelease")) {
                        continue;
                    }
                    JSONArray assets = r.optJSONArray("assets");
                    String url = null;
                    long size = 0;
                    for (int k = 0; assets != null && k < assets.length(); k++) {
                        JSONObject a = assets.getJSONObject(k);
                        if (a.optString("name", "").toLowerCase().endsWith(".apk")) {
                            url = a.optString("browser_download_url", null);
                            size = a.optLong("size", 0);
                            break;
                        }
                    }
                    if (url == null || !url.startsWith("https://")) {
                        continue;  // a release without its APK (yet)
                    }
                    // the newest published (ISO 8601 in UTC: compared as text)
                    String at = r.optString("published_at", "");
                    if (best == null || at.compareTo(bestAt) > 0) {
                        best = r;
                        bestAt = at;
                        bestApk = url;
                        bestSize = size;
                    }
                }
                if (best == null) {
                    s = "none";
                } else {
                    String published = stripV(best.optString("tag_name", best.optString("name", "?")));
                    offerUrl = bestApk;
                    offerSize = bestSize;
                    offerVersion = published;
                    s = compareVersions(published, local) > 0 ? "new\t" + published + "\t" + local
                                                               : "latest\t" + local + "\t" + published;
                }
            } catch (UnknownHostException e) {
                s = "error\toffline";
            } catch (Throwable e) {
                s = "error\t" + shortWhy(e);
            }
            set(s);
        });
    }

    // ---- 2. the download -----------------------------------------------------------------------------------

    static void download(Context app) {
        final String url = offerUrl, version = offerVersion;
        final long size = offerSize;
        if (url == null) {
            return;
        }
        start("download", () -> {
            File apk = apkFile(app);
            set("download\t0\t" + version);
            try {
                File dir = apk.getParentFile();
                if (dir != null && !dir.isDirectory() && !dir.mkdirs()) {
                    throw new IOException("no folder");
                }
                if (apk.exists() && !apk.delete()) {
                    throw new IOException("old file");
                }
                long got = fetch(url, apk, size, version);
                String bad = verify(app, apk, size, got);
                if (bad != null) {
                    if (!apk.delete()) {
                        Log.w(TAG, "update: could not delete " + apk);
                    }
                    set("bad\t" + bad);
                    return;
                }
                set("ready\t" + version);
            } catch (UnknownHostException e) {
                apk.delete();
                set("dlerror\toffline");
            } catch (Throwable e) {
                apk.delete();
                set("dlerror\t" + shortWhy(e));
            }
        });
    }

    // The asset into `to`, following GitHub's redirects (to its file storage) by hand, a few at most; the
    // progress into the state. Returns the bytes written.
    private static long fetch(String url, File to, long size, String version) throws IOException {
        HttpURLConnection c = null;
        try {
            for (int hop = 0;; hop++) {
                c = open(url, "application/octet-stream");
                c.setInstanceFollowRedirects(false);
                int code = c.getResponseCode();
                if (code >= 300 && code < 400) {
                    String next = c.getHeaderField("Location");
                    c.disconnect();
                    c = null;
                    if (next == null || hop >= 5) {
                        throw new IOException("redirects");
                    }
                    url = new URL(new URL(url), next).toString();
                    if (!url.startsWith("https://")) {
                        throw new IOException("not https");
                    }
                    continue;
                }
                if (code != 200) {
                    throw new IOException("HTTP " + code);
                }
                break;
            }
            long total = size > 0 ? size : c.getContentLengthLong();
            long got = 0;
            int shown = -1;
            try (InputStream in = c.getInputStream(); OutputStream out = new FileOutputStream(to)) {
                byte[] buf = new byte[1 << 16];
                for (int n; (n = in.read(buf)) > 0;) {
                    out.write(buf, 0, n);
                    got += n;
                    if (total > 0) {
                        int pct = (int) Math.min(100, got * 100 / total);
                        if (pct != shown) {
                            shown = pct;
                            status = "download\t" + pct + "\t" + version;
                        }
                    }
                }
            }
            return got;
        } finally {
            if (c != null) {
                c.disconnect();
            }
        }
    }

    // Why the downloaded APK does not fit (null: it does): its size as GitHub said, its package and a
    // versionCode over the installed one.
    private static String verify(Context c, File apk, long size, long got) {
        if (got <= 0 || apk.length() != got || (size > 0 && got != size)) {
            return "size";
        }
        PackageInfo pi = c.getPackageManager().getPackageArchiveInfo(apk.getPath(), 0);
        if (pi == null) {
            return "unreadable";
        }
        if (!c.getPackageName().equals(pi.packageName)) {
            return "package";
        }
        long code = Build.VERSION.SDK_INT >= 28 ? pi.getLongVersionCode() : pi.versionCode;
        if (code <= installedCode(c)) {
            return "version";
        }
        return null;
    }

    // ---- 3. the install -------------------------------------------------------------------------------------

    // From the panel's Instalar (the layer has made its files safe first). On the caller's thread: only
    // starts things (the session's copy on a thread of its own).
    static void install(Context app) {
        File apk = apkFile(app);
        if (!apk.isFile()) {
            set("dlerror\tno file");
            return;
        }
        if (!app.getPackageManager().canRequestPackageInstalls()) {
            // "install unknown apps" for this app: its own page in the settings (a 2D panel over the game)
            set("permission");
            try {
                Intent i = new Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                                      Uri.parse("package:" + app.getPackageName()));
                i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                app.startActivity(i);
            } catch (Throwable e) {
                Log.w(TAG, "update: the unknown apps setting could not be opened", e);
            }
            return;
        }
        start("install", () -> {
            set("installing");
            try {
                session(app, apk);
            } catch (Throwable e) {
                Log.w(TAG, "update: no installer session, the install intent instead", e);
                try {
                    Intent i = new Intent(Intent.ACTION_INSTALL_PACKAGE);
                    i.setDataAndType(ApkProvider.uri(app), "application/vnd.android.package-archive");
                    i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_GRANT_READ_URI_PERMISSION);
                    app.startActivity(i);
                } catch (Throwable e2) {
                    set("insterror\t" + shortWhy(e2));
                }
            }
        });
    }

    // A PackageInstaller session with the APK (the package's own update: the data and the saves stay); the
    // installer's answer comes to InstallResult.
    private static void session(Context c, File apk) throws IOException {
        PackageInstaller pi = c.getPackageManager().getPackageInstaller();
        PackageInstaller.SessionParams sp = new PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL);
        sp.setAppPackageName(c.getPackageName());
        sp.setSize(apk.length());
        int id = pi.createSession(sp);
        try (PackageInstaller.Session s = pi.openSession(id)) {
            try (InputStream in = new FileInputStream(apk); OutputStream out = s.openWrite(APK_NAME, 0, apk.length())) {
                byte[] buf = new byte[1 << 16];
                for (int n; (n = in.read(buf)) > 0;) {
                    out.write(buf, 0, n);
                }
                s.fsync(out);
            }
            Intent i = new Intent(c, InstallResult.class);
            int flags = PendingIntent.FLAG_UPDATE_CURRENT | (Build.VERSION.SDK_INT >= 31 ? PendingIntent.FLAG_MUTABLE : 0);
            s.commit(PendingIntent.getBroadcast(c, id, i, flags).getIntentSender());
        } catch (IOException | RuntimeException e) {
            pi.abandonSession(id);
            throw e;
        }
    }

    // The installer's answer: its confirmation to show (the system's dialog), or how it ended.
    public static final class InstallResult extends BroadcastReceiver {
        @Override
        public void onReceive(Context c, Intent i) {
            int st = i.getIntExtra(PackageInstaller.EXTRA_STATUS, PackageInstaller.STATUS_FAILURE);
            String msg = i.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE);
            Log.i(TAG, "update: installer status " + st + (msg != null ? " " + msg : ""));
            if (st == PackageInstaller.STATUS_PENDING_USER_ACTION) {
                Intent confirm = i.getParcelableExtra(Intent.EXTRA_INTENT);
                if (confirm != null) {
                    confirm.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                    try {
                        c.startActivity(confirm);
                    } catch (Throwable e) {
                        set("insterror\t" + shortWhy(e));
                    }
                }
            } else if (st == PackageInstaller.STATUS_FAILURE_ABORTED) {
                set("ready\t" + (offerVersion != null ? offerVersion : "?"));  // cancelled: Instalar again
            } else if (st != PackageInstaller.STATUS_SUCCESS) {
                set("insterror\t" + (msg != null && !msg.isEmpty() ? clip(msg) : "status " + st));
            }
        }
    }

    // The downloaded APK for ACTION_INSTALL_PACKAGE (the fallback): this one file, read only, to whoever the
    // intent grants it (FLAG_GRANT_READ_URI_PERMISSION); not exported. (A FileProvider without androidx.)
    public static final class ApkProvider extends ContentProvider {
        static Uri uri(Context c) {
            return Uri.parse("content://" + c.getPackageName() + ".updates/" + APK_NAME);
        }

        private File file() {
            return apkFile(getContext());
        }

        @Override
        public boolean onCreate() {
            return true;
        }

        @Override
        public ParcelFileDescriptor openFile(Uri uri, String mode) throws FileNotFoundException {
            if (!APK_NAME.equals(uri.getLastPathSegment()) || !"r".equals(mode)) {
                throw new FileNotFoundException(uri.toString());
            }
            return ParcelFileDescriptor.open(file(), ParcelFileDescriptor.MODE_READ_ONLY);
        }

        @Override
        public String getType(Uri uri) {
            return "application/vnd.android.package-archive";
        }

        @Override
        public Cursor query(Uri uri, String[] projection, String selection, String[] args, String sort) {
            MatrixCursor m = new MatrixCursor(new String[] {OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE});
            m.addRow(new Object[] {APK_NAME, file().length()});
            return m;
        }

        @Override
        public Uri insert(Uri uri, ContentValues values) {
            return null;
        }

        @Override
        public int delete(Uri uri, String selection, String[] args) {
            return 0;
        }

        @Override
        public int update(Uri uri, ContentValues values, String selection, String[] args) {
            return 0;
        }
    }

    // ---- HTTP and versions ----------------------------------------------------------------------------------

    private static HttpURLConnection open(String url, String accept) throws IOException {
        HttpURLConnection c = (HttpURLConnection) new URL(url).openConnection();
        c.setConnectTimeout(10000);
        c.setReadTimeout(20000);
        c.setRequestProperty("Accept", accept);
        c.setRequestProperty("User-Agent", USER_AGENT);  // generic: nothing of the player
        c.setUseCaches(false);
        return c;
    }

    private static byte[] get(String url, String accept) throws IOException {
        HttpURLConnection c = open(url, accept);
        try {
            int code = c.getResponseCode();
            if (code != 200) {
                throw new IOException("HTTP " + code);
            }
            try (InputStream in = c.getInputStream()) {
                ByteArrayOutputStream out = new ByteArrayOutputStream();
                byte[] buf = new byte[8192];
                for (int n; (n = in.read(buf)) > 0;) {
                    out.write(buf, 0, n);
                }
                return out.toByteArray();
            }
        } finally {
            c.disconnect();
        }
    }

    // short, to fit the panel's line ("HTTP 403", the exception's name)
    private static String shortWhy(Throwable e) {
        return clip(e.getMessage() != null ? e.getMessage() : e.getClass().getSimpleName());
    }

    private static String clip(String s) {
        s = s.replace('\t', ' ').replace('\n', ' ');
        return s.length() > 32 ? s.substring(0, 32) : s;
    }

    static String stripV(String v) {
        v = v.trim();
        return v.startsWith("v") || v.startsWith("V") ? v.substring(1) : v;
    }

    // Versions by their numbers: 2.3 > 2.2.3-bordesfinos > 2.2.3 > 2.2.2, 1.0.6.1 > 1.0.6. The dotted numbers
    // first (missing ones are 0); then, with the same numbers, a suffix's own numbers (fase2 > fase1), and a
    // suffix over none (a test build is made on top of its version). Only to decide whether to offer a
    // download: the APK's versionCode decides whether it is installed (verify).
    static int compareVersions(String a, String b) {
        String[] pa = splitVersion(stripV(a)), pb = splitVersion(stripV(b));
        int c = compareNumbers(numbers(pa[0]), numbers(pb[0]));
        if (c != 0) {
            return c;
        }
        if (pa[1].isEmpty() != pb[1].isEmpty()) {
            return pa[1].isEmpty() ? -1 : 1;
        }
        return compareNumbers(numbers(pa[1]), numbers(pb[1]));
    }

    // "1.0.8-fase1" -> {"1.0.8", "fase1"}
    private static String[] splitVersion(String v) {
        int i = 0;
        while (i < v.length() && (Character.isDigit(v.charAt(i)) || v.charAt(i) == '.')) {
            i++;
        }
        String rest = v.substring(i);
        while (!rest.isEmpty() && !Character.isLetterOrDigit(rest.charAt(0))) {
            rest = rest.substring(1);
        }
        return new String[] {v.substring(0, i), rest};
    }

    private static List<Long> numbers(String s) {
        List<Long> out = new ArrayList<>();
        Matcher m = Pattern.compile("\\d+").matcher(s);
        while (m.find()) {
            try {
                out.add(Long.parseLong(m.group()));
            } catch (NumberFormatException e) {
                out.add(Long.MAX_VALUE);
            }
        }
        return out;
    }

    private static int compareNumbers(List<Long> a, List<Long> b) {
        for (int i = 0; i < Math.max(a.size(), b.size()); i++) {
            long x = i < a.size() ? a.get(i) : 0, y = i < b.size() ? b.get(i) : 0;
            if (x != y) {
                return x < y ? -1 : 1;
            }
        }
        return 0;
    }
}
