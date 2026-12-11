# WakerQuest

## En español

WakerQuest lleva un juego de aventuras de GameCube de 2002 (disco GZLP01) a las Meta Quest 3, sin emulación: el juego
compilado desde su decompilación, en una pantalla gigante, en 3D, como maqueta o como ventana en tu habitación.

**No incluye nada de Nintendo; necesitas tu propia copia del disco europeo GZLP01.** Este repositorio y el APK
solo traen código: ni la imagen del disco, ni gráficos, ni sonidos, ni textos del juego. El APK lee los datos
de tu propia ISO cada vez que arranca.

### Instalación en las Quest

1. Saca la ISO de tu propio disco europeo (GZLP01, revisión 0): `.iso` y, desde la 1.5, también `.ciso` y
   `.nkit.iso` (no `.rvz`).
2. Instala el APK de la sección *Releases* con SideQuest o con `adb install -r WakerQuest-<versión>.apk`.
   Para actualizar usa siempre `install -r` y no desinstales: al desinstalar se borra tu partida.
3. Copia la ISO a la carpeta `Download` de las gafas, abre WakerQuest y elígela en el selector.
4. Las opciones de pantalla, 3D, maqueta, ventana y ambiente están en el panel de ajustes de las gafas, que se
   abre y se cierra con grip izquierdo + Y.

### Novedades de la 2.61

- **Apuntar en modo Ventana como en Inmersivo y Maqueta:** con el arco, el bumerán, el gancho y el garfio la cámara
  se queda detrás de Link (ya no pasa a primera persona, donde solo se veía su brazo) y Link gira hacia el punto rojo
  del láser de la mano derecha, así que los tiros van donde apuntas.

### Novedades de la 2.60

- **Aviso de actualización al arrancar:** el juego mira en GitHub si hay una versión nueva. Si la hay, aparece una
  carta pegada a la esquina de arriba a la derecha del marco (pantalla gigante o ventana) con «Update» y la versión.
  Apúntale con el láser de la mano derecha y aprieta el gatillo: se descarga, se ve el porcentaje en la carta y al
  terminar se abre el instalador de Android. Tu partida y tus ajustes se conservan. La primera vez Android pide
  permitir instalar apps desconocidas: permítelo y vuelve a pulsar la carta.
- **Opción *Buscar al arrancar*** (panel, pestaña Acerca de; `update_check_start` en `xr.ini`): activada por
  defecto. Desactívala si no quieres que el juego consulte GitHub al arrancar; el botón *Buscar actualización*
  sigue ahí.

### Novedades de la 2.55

- **Más nitidez con la misma GPU en inmersivo y maqueta:** cada ojo se dibuja con la forma de lo que ve (más estrecho
  que la ventana del juego), así que no se gastan píxeles fuera de la vista. Por eso la resolución por defecto sube a
  1728 líneas en los dos modos (`eye_aspect` en `xr.ini`). El HUD conserva su proporción.
- **Reproyección más ligera:** la malla de cada ojo tiene un tope de vértices, y cuando la cabeza está quieta se
  reutiliza la última imagen en lugar de volver a dibujarla. Además, los ojos se copian una sola vez por frame en vez
  de dos.
- **Resolución dinámica sin bajadas en falso:** ya no baja la resolución durante los segundos que siguen a cargar
  una zona, ni cuando las gafas pierden el foco (el menú del sistema, al quitártelas), ni cuando el juego va a su
  ritmo con la GPU desocupada.
- **Apuntar con la mano con todas las armas:** el arco, el bumerán, el gancho y la cuerda con gancho se apuntan con
  el láser de la mano derecha en los modos inmersivo, maqueta y ventana. En inmersivo y maqueta Link sigue en
  tercera persona y la cámara no se mueve (ni al fijar objetivo con Z). En la ventana, la cámara sube o baja cuando
  el punto llega al borde de arriba o de abajo; hacia los lados se gira con el stick.
- **Nueva opción "Apuntar: arriba mira arriba"** (panel, pestaña General): al apuntar en primera persona, el stick
  izquierdo hacia arriba sube la mira. Desactivada por defecto, como en el juego original.
- **HUD a dos manos:** en ventana, inmersivo y maqueta, con grip + gatillo en las dos manos y separándolas o
  juntándolas, el HUD cambia de tamaño. Con una mano se mueve apuntándole, como antes.
- **Ambiente en la ventana:** con los grips apuntando fuera de la ventana (al suelo) mueves y giras el ambiente; con
  las dos manos también cambias su tamaño.
- **Los animales del ambiente ya no se amontonan:** las gaviotas que siguen al barco, los cangrejos y las luciérnagas
  guardan entre sí la distancia que tienen en el juego.
- **El polen del Bosque Prohibido** sale en tu habitación a la mitad de tamaño.

### Novedades de la 2.4.1

- **Resolución de la ventana con tope de 1,20 (1296 líneas).** Por encima de eso la GPU de las gafas no llega y el
  juego se traba. Un valor mayor en `xr.ini`, o `0`, se recorta a 1296 al leerlo.
- **La resolución dinámica ya no se atasca:** antes no bajaba del 70 % de la resolución elegida; ahora puede seguir
  bajando hasta unas 756 líneas (`dynres_floor_lines` en `xr.ini`). La subida no cambia.
- **Consejo:** deja la ventana a 72 Hz (pestaña Ventana, Frecuencia). A 90 Hz las gafas pintan más veces la
  ventana y le quitan GPU al juego.

### Novedades de la 2.4

- **Bordes finos en la reproyección (por defecto):** al mover la cabeza, el borde de lo cercano se busca píxel a
  píxel en lugar de recortarse por celdas, así que las siluetas se ven más nítidas y sin escalones. El modo de la
  2.2 sigue en el panel, pestaña Rendimiento, *Bordes de la reproyección: Recorte (2.2)*, o con
  `reprojection_edge_mode = 0` en `xr.ini`.
- **Actualizar desde las gafas:** en el panel, pestaña Acerca de, *Buscar actualización* mira si hay una versión
  nueva en GitHub (solo al pulsarlo; nada se comprueba al arrancar). Si la hay, *Actualizar* la descarga y
  comprueba, e *Instalar* abre el instalador del sistema. La primera vez Android pide permitir instalar apps
  desconocidas. Tu partida y tus ajustes se conservan.

### Novedades de la 2.2

- **Reproyección con una malla más fina:** la malla se ajusta a la profundidad del juego (un vértice cada 3
  texels de profundidad, que tiene la mitad de líneas que la imagen; cada 4 o más solo si la profundidad pasa de
  900 texels de lado, para no superar unos 300 vértices por lado) y desaparece la pequeña cuadrícula que se veía
  al moverte, sobre todo a resoluciones bajas. Nueva clave `reprojection_grid` en `xr.ini` (`1` = malla fina, por
  defecto; `0` = la malla de la 2.1).
- **Nuevos valores por defecto** de resolución y de cada modo (pantalla, ventana, maqueta e inmersivo) para las
  instalaciones nuevas. Una instalación existente conserva su `xr.ini` tal cual; las claves que falten toman el
  valor por defecto, salvo `stereo_resolution`, `window_resolution` y `diorama_resolution`, que toman el de
  `resolution`, y `stereo_refresh`, `window_refresh` y `diorama_refresh`, que toman el de `refresh`.
- **La ventana, a resolución fija:** dibuja siempre con `window_resolution`, sea cual sea su tamaño; solo la
  bajan la resolución dinámica y la térmica. `window_res_by_size = 1` recupera lo de antes (menos líneas a partir de 1,6 m).
- **Resolución según la temperatura:** si las gafas se calientan (margen térmico de Android por encima de
  `thermal_headroom_high` = 0,85, o estado moderado), la resolución baja un escalón al momento y otro cada 20 s hasta `thermal_min`
  (0,6) y vuelve a subir uno tras 60 s por debajo de `thermal_headroom_low` (0,7). Clave `thermal_dynres`
  (`1` por defecto), independiente de `dynres`.
- **Resolución dinámica más rápida:** baja un escalón tras 1 s por debajo de 27 fps (`dynres_down_s`), dos de
  golpe por debajo de 20 fps (`dynres_drop2_fps`), sin esperar a la vegetación adaptativa; sube tras 10 s a
  30 fps (`dynres_up_s`).

### Novedades de la 2.1

- **Reproyección, bordes corregidos (en parte):** los objetos cercanos ya no se estiran como una lámina de goma
  al levantarte de golpe o mover la cabeza a los lados: las siluetas cercanas se mueven enteras y el hueco que
  destapan se rellena con el fondo. Con la cabeza quieta la imagen es igual que en la 2.0. No es perfecto: el
  contorno sigue la resolución de la profundidad (algo escalonado) y los huecos grandes se rellenan con fondo
  estirado. Cuesta algo más de GPU que la 2.0 (más de 1 ms por refresco en las pruebas); si notas tirones,
  `reprojection_edges = 0` en `xr.ini` vuelve a la 2.0 (`2` = diagnóstico, tiñe los bordes detectados).

### Novedades de la 2.0

- **Más fluido en Ventana, Maqueta e Inmersivo (reproyección):** el juego se pinta a 30 fps, pero ahora la
  imagen se recoloca en cada refresco del visor a la posición actual de tus ojos, usando la profundidad del
  propio juego. Lo cercano ya no da saltitos al girar o mover la cabeza. A cambio se ven algunas distorsiones en
  los bordes de los objetos cercanos al moverte. Se apaga con la casilla *Reproyección* de la pestaña Rendimiento
  o con `reprojection = 0` en `xr.ini`. La idea viene de [GalaxyQuest](https://github.com/bigmak94/GalaxyQuest).
- **El marco de la ventana, quieto:** con la reproyección, el borde de la ventana se queda en su sitio al mover
  la cabeza.
- **Ciclos, más fácil:** en el combate del tornado (las tres flechas), las flechas que van más o menos hacia él
  le buscan y su zona de impacto es más grande. Solo en ese combate.
- **El sonido se para al cerrar la app.**

### Novedades de la 1.6.1

- **El ojo, centrado:** la textura del disco es solo una cuarta parte del ojo (el juego la repite en espejo), y
  la 1.6 la mostraba sola, con la pupila arriba a la derecha. Ahora se monta el ojo entero, con la pupila en el
  centro, justo donde apuntas.

### Novedades de la 1.6

- **Botón Passthrough en General:** la fila *Passthrough (tu habitación)* pasa de la pestaña Pantalla a General y
  ahora vale para todos los modos (pantalla, ventana, maqueta y Techo abierto; el Inmersivo sigue tapando la
  habitación). Apagado, alrededor se ve negro.
- **Interruptor de ojo encima de la pantalla:** en Pantalla y en Ventana flota un
  ojo encima de la pantalla gigante o de la ventana. Apunta con la mano derecha (sale el rayo y el punto rojo) y
  pulsa el gatillo: el ojo se cierra y se abre el Techo abierto; otra vez, se reabre y el techo se cierra. Suena
  como el interruptor del juego y un cofre al abrirse. El ojo se lee de tu propio disco; si no se puede, sale un botón genérico.
- **Playa virtual:** con el passthrough apagado, el Techo abierto ya no deja ver tu habitación: las paredes
  bajan, el suelo se abre y aparece una isla de arena y césped que se hunde en el mar.

### Novedades de la 1.5

- **Quitarse el visor ya no cierra el juego:** al quitártelo (o si salta un aviso del sistema, como el permiso de
  la configuración de espacio) el juego se queda en pausa, con la música parada, y sigue donde estaba al volver a
  ponértelo. Cerrar la app desde el menú de las gafas sigue cerrando el juego.
- **Inglés por defecto:** en una instalación nueva, el panel de ajustes y los textos del juego salen en inglés.
  Si ya tenías elegido el español (en el panel o en *Idioma del juego*), se queda como estaba.
- **Aviso al arrancar:** durante 5 s se ve «Grip izquierdo + Y: menú VR», en el idioma del panel.
- **Maqueta:** el stick derecho con un grip pulsado solo cambia la escala del mundo si lo mueves después de cerrar
  el grip; si ya lo estabas moviendo para girar la cámara, no hace nada hasta que vuelva al centro. Antes, apoyar
  el dedo en el grip mientras girabas la cámara encogía el mundo hasta casi desaparecer y solo se veían los
  bocadillos. *Recolocar* y grip + clic del stick derecho devuelven también su tamaño (3 m) y su escala (60 m).
- **Pantalla a 90 Hz:** en una instalación nueva, el modo Pantalla arranca a 90 Hz; a 72 Hz los 30 fps del juego
  daban saltos al girar la cámara. Si ya tenías una frecuencia elegida, se queda.
- **Discos:** además de `.iso`, se aceptan `.ciso` y `.nkit.iso`.

### Novedades de la 1.4

**Modo Inmersivo** (nuevo, en Modo, pestaña General)

- El mundo te rodea y lo ves desde la cámara del juego moviendo la cabeza, sin pantalla ni ventana. No se ve tu habitación ni el Techo abierto.
- **Tamaño del mundo:** grip + stick derecho, con Link de 30 cm a 1 m.
- **Cámara:** grip izquierdo + stick izquierdo la mueve adelante y atrás, y grip derecho + stick izquierdo la sube y la baja.
- **Pestaña Inmersivo:** los mismos ajustes, más la resolución propia del modo, de 540 a 1620 líneas (1080 de inicio).

**Apuntar con la mano** (solo en modo Inmersivo)

- Con el arco y el bumerán, la cámara se queda como estaba. Apuntas con el mando derecho, sin usar el stick: sale un láser con un punto rojo donde choca, y Link dispara hacia ese punto.
- El telescopio, la cámara de fotos, el gancho y el garfio siguen usando la pantalla gigante.

**Techo abierto**

- El mar tiene ahora ondulaciones hechas con senos compuestos y una red de líneas de espuma blanca con una copia más oscura al lado, todo calculado, sin texturas. Siguen las crestas que aparecen y se desvanecen.

Sigue pendiente la mancha de rayas amarillas y azules en el HUD, debajo del botón A.

### Novedades de la 1.3

**Correcciones de texturas**

- **Mar del juego:** con el mar en calma, sobre todo alrededor de las islas, salían franjas rectas de rayitas y puntos que aparecían y desaparecían cada pocos segundos. La malla del mar enviaba las coordenadas de textura desalineadas tras un índice de 16 bits, y la gráfica de las Quest las leía mal. Ahora van alineadas y las olas se ven bien.
- **Cielo y mar del Techo abierto:** un cálculo daba resultados distintos en la gráfica de las Quest y dejaba cortes rectos en las nubes y cuadrados en el mar. Ahora usa enteros de 32 bits y calcula la dirección de cada píxel por separado. El mar y las nubes de esta opción son calculados, sin texturas.

Sigue pendiente una mancha de rayas amarillas y azules en el HUD, debajo del botón A.

**Techo abierto** (pestaña Ambiente, apagado de inicio)

- El techo de tu habitación se abre, las paredes bajan hasta la altura que elijas (1 m de inicio) y alrededor ves cielo y mar. Al asomarte, se ve el mar por debajo del suelo.
- Usa las paredes, el suelo y el techo guardados en la configuración de espacio de las Quest. La primera vez pide permiso (hasta la 1.4, al concederlo el juego se cerraba; desde la 1.5 sigue donde estaba). Sin esos datos, usa un círculo de tamaño ajustable.
- El mar tiene el color del juego, ondulaciones suaves y crestas que aparecen y se desvanecen. El cielo sigue los colores y la hora del juego, con sol, luna, estrellas y nubes.
- Con tormenta, las nubes se vuelven negras y hay más oleaje y crestas. Los rayos caen a la vez que los del juego. Dentro de cuevas y casas se mantiene el último cielo.

**Modo ambiente**

- **Flores:** nueva opción «Flores en tu habitación». Las flores que salen en la pantalla del juego aparecen en tu suelo como los personajes, y se quedan fijas mientras sigan en pantalla.
- **Gaviotas:** ahora miden la mitad.

**Fluidez**

- Cuando baja el framerate, la hierba y las flores del juego se recortan antes que el resto, y de la parte más lejana solo se dibuja una de cada dos. Si la caída es fuerte, el recorte es mayor y más rápido.

### Novedades de la 1.2.2

- **Lo que sale de la ventana:** ya no se corta en forma de pirámide. Ahora llega hasta un límite redondo, como medio cilindro delante de la ventana, con su ancho y su alto. Hacia ti llega lo que marquen «Fondo de la ventana» y «Cuánto sale», el menor de los dos. Con el fondo muy bajo sale muy poco, así que súbelo para notarlo.
- **Fondo de la ventana con los mandos:** grip izquierdo + stick izquierdo arriba o abajo lo cambia y enseña el valor en un letrero. Se guarda al soltar.
- **Altura de la cámara en Ventana:** pasa a grip derecho + stick izquierdo.

### Novedades de la 1.2.1

- **3D con el arco:** al apuntar, el arco queda tan cerca de la cámara que se perdía el foco, sobre todo en un ojo. Ahora, mientras apuntas en primera persona con la pantalla a la vista (también al apuntar desde Ventana), el 3D usa su propia profundidad y al dejar de apuntar vuelve tu valor normal, sin tocarlo. Se ajusta con grip + stick derecho mientras apuntas o con la fila «3D con el arco» de la pestaña Pantalla 3D.
- **Mira del arco:** punto rojo como el del garfio, en tierra y en el barco. Marca el centro de la cámara y la flecha sale de la mano, así que de cerca puede desviarse un poco.

### Novedades de la 1.2

- **Modo:** ahora son cuatro, en este orden: Pantalla, Pantalla 3D, Ventana y Maqueta. El interruptor «3D en la
  pantalla» desaparece: Pantalla 3D lleva siempre el 3D y Pantalla nunca. Si ya jugabas en pantalla con el 3D
  encendido, entrarás en Pantalla 3D sin tocar nada.
- **Botones:** el panel de ajustes se abre y se cierra con grip izquierdo + Y (también cierra el menú del juego). El
  clic del stick izquierdo pasa a ser la cruceta arriba: el mapa y la carta náutica.
- **Cámara del juego en pantalla:** nueva fila en la pestaña Pantalla 3D, también con grip izquierdo + stick
  izquierdo arriba o abajo, para acercarla o alejarla. No actúa en cinemáticas, diálogos ni primera persona.
- **Frecuencia y resolución por modo:** cada modo tiene las suyas en su pestaña; las de Rendimiento son las de
  Pantalla 2D. Al cambiar de modo cambian los Hz de las gafas. Los preajustes siguen poniéndolas en todos los modos.
- **Fuera:** «Bordes planos», «3D intenso con el Helmaroc» y «Más potencia de GPU», siempre apagados, también en el
  preajuste Máximo. Los preajustes ya no cambian el 3D.
- **Cinemáticas:** se ven en la pantalla gigante en 3D en todos los modos y al acabar vuelves a tu modo (fila
  «Cinemáticas en pantalla 3D»).
- **Tamaño de la pantalla:** la separación del 3D ya no crece con el ancho de la pantalla, y con un grip + stick
  derecho se cambia la escala del mundo en ella.
- **Menos tirones:** el ambiente en modo pantalla ya no obliga a recrear la imagen cada vez que aparece o desaparece.

### Novedades de la 1.1.7

- **Arreglo de los mandos: en algunas Quest 3 no funcionaban los botones del juego (ni siquiera Start).**
  - **Por qué pasaba:** en esas gafas, el sistema presenta también los Touch Plus como un mando Android normal
    (Oculus, modelo 0x13A0). Ese mando ocupaba el puerto 1 del juego y el mando de WakerQuest pasaba al puerto 2.
    El juego solo lee el puerto 1, y por ahí no llegaba ningún botón. Los grips sí funcionaban, porque los
    gestionan las gafas directamente.
  - **Qué cambia:** ese mando del sistema se ignora y el mando de WakerQuest queda siempre en el puerto 1. Un mando
    Bluetooth real suma sus botones a los de los Touch, así que funcionan los dos a la vez.

### Novedades de la 1.1.6

- **La cruceta de la GameCube, por fin en los mandos:** se hace con el grip y un botón de la misma mano. Pulsa el
  botón nada más cerrar el grip; si no has movido la mano, no se mueve nada de lo que agarrabas.

  | Mandos | Cruceta | Para qué |
  |---|---|---|
  | Grip izquierdo + Y (desde la 1.2: clic del stick izquierdo, L3) | Arriba | Mapa de la mazmorra y carta náutica |
  | Grip izquierdo + X | Abajo | Cerrar el mapa |
  | Grip derecho + B | Izquierda | Minimapa |
  | Grip derecho + A | Derecha | Minimapa |

  Mientras aprietas un grip, los botones de esa mano no llegan al juego como A/B/X/Y.

  Desde la 1.2, grip izquierdo + Y abre y cierra el panel de ajustes, y la cruceta arriba pasa al clic del stick
  izquierdo (L3).

### Novedades de la 1.1.5

- **Modo ventana:** el HUD se mueve y se escala aparte de la ventana (grip + gatillo apuntando al HUD, o el
  interruptor *Mover el HUD con los grips* en la pestaña Ventana; *Restablecer HUD* lo devuelve a su sitio).
  Lo que sale de la ventana ya no deja ver la habitación a través: detrás se ve el juego.
- **Cinemáticas y diálogos** en 3D sin salirse de la pantalla (se ajusta al personaje más cercano); el 3D
  intenso queda para las escenas del Helmaroc.
- **Ambiente en la habitación:** la luciérnaga del bosque, la princesa Zelda, el Helmaroc también en la
  Fortaleza, la Gran Hada y Valú en pequeño, la niebla por debajo de la cabeza y los objetos que recibes.
  Jabun ya no sale (es demasiado grande).
- **Grips en modo pantalla con *Mover el ambiente*:** si apuntas a la pantalla se mueve la pantalla; si no, el
  ambiente.
- **Arreglos traídos de SwitchWaker:** el cuelgue al congelar un Mothula con flechas de hielo (que luego colgaba
  cada arranque), los shaders guardados en cuanto se compilan, los cañones del Arrecife del Ojo y las X de las
  cartas.
- **Valores por defecto nuevos** (solo instalaciones nuevas): arranca en ventana, con una configuración probada
  en Quest 3; la opción *Ventana* también está en el menú de opciones del juego.
- Pendiente: el minimapa de las mazmorras se ve corrupto en las Quest (también en Dolphin del Quest).

### Novedades de la 1.1.1

- **Sin vibración ni tirones:** la imagen de las gafas ya no espera a que el juego termine de pintar; aunque el
  juego vaya cargado, la cabeza, los mandos y los paneles siguen a la frecuencia del visor.
- **Resolución dinámica** con los frames que se ven de verdad: baja hasta el mínimo cuando hace falta y no
  oscila.
- **Maqueta:** lo que queda fuera de la mesa ya no se pinta, así que zonas grandes como el Bosque Prohibido
  van mucho más ligeras.
- **Mandos de Quest 3 y Quest 3S:** perfiles Touch, Touch Plus y Touch Pro, con el mando simple de respaldo;
  si uno no está disponible se salta sin romper nada.
- **Modo ventana:** con los grips pulsados, el stick izquierdo arriba o abajo sube o baja la cámara dentro de
  la ventana, para que no se vea el suelo recortado bajo Link. Se guarda (`window_lift`) y está en la pestaña
  Ventana.
- **Pantalla de título** siempre en 2D; la opción *Título en 2D* desaparece del panel.
- **Ambiente:** las esporas del Bosque Prohibido se ven en la habitación.

### Novedades de la 1.1

- **Mandos:** L3 abre y cierra el panel de ajustes (desde la 1.2 es grip izquierdo + Y; L3 es la cruceta
  arriba) (y cierra el menú de opciones del juego); ≡ del mando
  izquierdo es START. Los grips, en todos los modos, mueven y giran lo que agarras (pantalla, ventana, maqueta,
  ambiente o paneles) y los dos a la vez lo escalan; grip + clic del stick derecho lo devuelve a su sitio;
  grip + stick derecho cambia la escala del mundo. El Z del juego está en el clic del stick derecho.
- **Panel de ajustes** en nueve pestañas (General, Pantalla, Maqueta, Ventana, Ambiente, Escenas, Rendimiento,
  Mandos y Acerca de), en español, inglés y francés. En *Acerca de*, el botón *Buscar actualización* compara tu
  versión con la última publicada aquí (solo consulta, no descarga nada).
- **Pantalla de título** en pantalla plana 2D y con la vegetación y los personajes lejanos recortados, para que
  vaya fluida; al pulsar Start vuelve tu modo (*Título en 2D*, en General).
- **Ambiente en la habitación:** las partículas (viento, lluvia, nieve) centradas en ti y giradas como las ve la
  cámara del juego; los personajes, los cerdos y el Helmaroc orientados como en la imagen de la cámara.
- **Modo ventana:** la imagen termina justo en el marco, sin fundido en los bordes.
- **Maqueta:** al apuntar en primera persona (gancho, arco, catalejo...) el stick sigue la cámara del juego.
- **Valores por defecto nuevos:** arranca en maqueta (con más resolución que la pantalla), con la cámara
  invertida en horizontal y la intro saltada.

### Agradecimientos / Credits

- **[mrchrisster](https://github.com/mrchrisster)**, por avisar de los fallos que arregla la 1.5 (el idioma, la maqueta que se alejaba,
  el juego que se cerraba al quitarse el visor, el menú VR, el mapa y la cámara libre) / for reporting the bugs 1.5 fixes.
- **T-Bone**, por su aportación sobre los formatos `.ciso` y `.nkit.iso` de Vimm's Lair / for the help with the
  `.ciso` and `.nkit.iso` formats from Vimm's Lair.
- **[bigmak94](https://github.com/bigmak94)**, autor de [GalaxyQuest](https://github.com/bigmak94/GalaxyQuest), el port
  a las Quest de un juego de plataformas de Wii: de su versión vienen la idea de volver a pintar la imagen con la
  pose de los ojos en cada refresco del visor (la reproyección de la 2.0), el panel de ajustes en el visor y su
  lienzo y fuente / for GalaxyQuest, where the 2.0 reprojection idea, the headset settings panel and its canvas
  and font come from.

## WakerQuest (English)

WakerQuest brings a 2002 GameCube adventure game (disc GZLP01) to the Meta Quest 3 without emulation: the
game built from its decompilation, on a giant screen, in 3D, as a diorama or through a window in your room.

**It includes nothing from Nintendo; you need your own copy of the European disc GZLP01.** This repository and
the APK hold only code: no disc image, graphics, sounds or game text. The APK reads your own ISO each time it
starts.

### Installing on the Quest

1. Dump your own European disc (GZLP01, revision 0): `.iso`, and from 1.5 also `.ciso` and `.nkit.iso`
   (not `.rvz`).
2. Install the APK from *Releases* with SideQuest or `adb install -r WakerQuest-<version>.apk`. To update, always
   use `install -r` and do not uninstall: uninstalling deletes your save.
3. Copy the disc image to the headset's `Download` folder, open WakerQuest and pick it in the selector.
4. The screen, 3D, diorama, window and ambience options are in the headset's settings panel (the VR menu):
   **left grip + Y** opens and closes it. The panel and the game's text are in English by default; the panel's
   General tab changes both (*Panel language*, *Game language*).

### Controls

| Controllers | Does |
|---|---|
| Left stick | Moves Link |
| Right stick | The game's camera (C stick) |
| A, B, X, Y | The GameCube's A, B, X, Y |
| Triggers | L and R |
| Right stick click | Z |
| ≡ (left controller) | START |
| **Left grip + Y** | Opens and closes the VR menu (and closes the game's options menu) |
| Left stick click (L3) | D-pad up: the dungeon map and the sea chart (up to 1.1.x it opened the panel) |
| Left grip + X | D-pad down: closes the map |
| Right grip + B / + A | D-pad left / right: the minimap |
| A grip on the screen, window, diorama or a panel | Holds it: moves and turns it; both grips also size it |
| Grip + right stick | The world's scale (move the stick after closing the grip) |
| Grip + right stick click | Puts what is held back in its place |

Taking the headset off pauses the game (from 1.5); it goes on where it was when you put it back on. Closing the
app from the headset's menu ends it; the game saves only when you save.

New in 1.6: the *Passthrough (your room)* switch moves to the panel's General tab and rules every mode; an eye switch floats above the giant screen and the window (point the right hand at it and pull the trigger) and
opens or closes the open roof; with passthrough off, the open roof becomes a virtual beach: the walls come down, the
floor opens onto an island of sand and grass that sinks into the sea.

New in 2.0: smoother Window, Diorama and Immersive modes. The game still draws at 30 fps, but the picture is
now moved to where your eyes are at every refresh of the headset, using the game's own depth, so near things no
longer jump as you turn or move your head; some distortion shows at the edges of near objects as you move. Turn
it off with *Reprojection* in the Performance tab or `reprojection = 0` in `xr.ini`. The idea comes from
[GalaxyQuest](https://github.com/bigmak94/GalaxyQuest). Also: the window's frame stays put, an easier Cyclos fight
in the tornado (arrows home in on him and he is easier to hit, only in that fight), and the sound stops when the
app is closed.

New in 2.1: near objects no longer stretch like a rubber sheet when you stand up quickly or move your head
sideways with reprojection on: near outlines move as a whole and the gap they uncover is filled with the
background. With your head still, the picture is the same as 2.0's. It is not perfect: outlines follow the
depth's resolution (a bit stepped) and big gaps are filled with stretched background. It costs a little more
GPU than 2.0 (over 1 ms a refresh in our tests); if you notice stutter, `reprojection_edges = 0` in `xr.ini`
goes back to 2.0 (`2` = diagnostics, tints the detected edges).

New in 2.4.1: the window's resolution is capped at 1.20 (1296 lines), since above that the headset's GPU cannot keep
up; dynamic resolution can now go on down to about 756 lines (`dynres_floor_lines`) instead of stopping at 70 % of
the chosen resolution. Tip: keep the window at 72 Hz; 90 Hz takes GPU away from the game.

New in 2.4: fine reprojection edges, on by default: as you move your head, near outlines are found pixel by pixel
instead of being cut by cells, so they look sharper and less stepped (*Reprojection edges: Cut (2.2)* in the
Performance tab, or `reprojection_edge_mode = 0` in `xr.ini`, goes back to 2.2). And updating from the headset:
*Check for updates* in the panel's About tab looks for a newer release on GitHub (only when pressed); *Update*
downloads and checks it and *Install* opens the system installer (the first time, Android asks to allow installing
unknown apps). Your save and settings are kept.

New in 2.2: reprojection with a finer mesh, fitted to the game's depth (a vertex every 3 depth texels, the depth
having half the picture's lines; every 4 or more only past 900 depth texels on a side, to stay under about 300
vertices a side), so the small grid you could see as you moved, mostly at lower resolutions, is gone. New `xr.ini`
key `reprojection_grid` (`1` = fine mesh, the default; `0` = 2.1's mesh). Also new resolution and mode defaults
(screen, window, diorama and immersive) for fresh installs; an existing install keeps its `xr.ini` as it is, and
keys missing from it take the defaults, except `stereo_resolution`, `window_resolution` and `diorama_resolution`,
which take `resolution`'s value, and `stereo_refresh`, `window_refresh` and `diorama_refresh`, which take
`refresh`'s. The window now always draws at `window_resolution`, whatever its size, lowered only by the dynamic
and thermal resolution (`window_res_by_size = 1` brings back fewer lines past 1.6 m). When the headset heats up (Android's
thermal headroom over `thermal_headroom_high`, 0.85, or a moderate thermal status) the resolution goes down a
step at once, another every 20 s, to `thermal_min` (0.6) and back up one after 60 s under `thermal_headroom_low` (0.7); key
`thermal_dynres` (`1` by default), independent of `dynres`. The dynamic resolution reacts faster: one step down
after 1 s under 27 fps (`dynres_down_s`), two under 20 fps (`dynres_drop2_fps`), without waiting for the
adaptive vegetation; up after 10 s at 30 fps (`dynres_up_s`).

New in 1.6.1: the eye switch is whole and centred (the disc's texture is a quarter of the eye, mirrored by the game).

### Credits

- **[mrchrisster](https://github.com/mrchrisster)**, for reporting the bugs 1.5 fixes: the language, the diorama zooming out, the game
  ending when the headset came off, the VR menu, the map and the free camera icon.
- **T-Bone**, for the help with the `.ciso` and `.nkit.iso` formats from Vimm's Lair.
- **[bigmak94](https://github.com/bigmak94)**, author of [GalaxyQuest](https://github.com/bigmak94/GalaxyQuest): the
  idea of drawing the picture again for the eyes' pose at every refresh of the headset (2.0's reprojection), the
  headset settings panel and its canvas and font come from it.

## About this repository

WakerQuest is a branch of [SwitchWaker](https://github.com/centollOS/SwitchWaker) that runs the same
native port on the Meta Quest (Android + OpenXR): the game on a big screen or a window in the room,
stereo, the room's ambience around the player. Its work lives in `android/` (the APK and the headset
layer, `android/xr/`), Aurora patches 0023-0038 in `native/patches/aurora/`, and a few hooks under
`native/src/pc/`; see [android/README.md](android/README.md) to build it.

It keeps SwitchWaker's history and license (MIT, `LICENSE`; third-party terms in `THIRD_PARTY.md`).
Upstream SwitchWaker is tracked as a remote and is not merged in unless chosen. Like SwitchWaker,
this repository holds no game data: no disc image, no extracted asset, no APK; you need your own disc.

The rest of this file is SwitchWaker's README.

# SwitchWaker

## What it is

SwitchWaker is an unofficial native port of a 2002 GameCube adventure game (disc ID `GZLE01`, USA,
revision 0, the reference; and `GZLP01`, Europe, revision 0, with its five languages) to the Mac,
Linux and the Switch (homebrew). The game is compiled from its decompilation
(the [`game/`](game/README.md) folder) and drawn with [Aurora](https://github.com/encounter/aurora);
there is no CPU emulation.

## Standing on the shoulders of others

SwitchWaker would not exist without these projects. The hard part, understanding the game, is
their work; this repository adds the layer that runs it on new hardware.

- **[zeldaret/tww](https://github.com/zeldaret/tww)**: the community decompilation of the game.
  The careful, byte-for-byte matching work of its contributors produced almost all of the code in
  [`game/`](game/README.md). Without it there is nothing to port.
- **[snrubrm/tww](https://github.com/snrubrm/tww)**: a personal fork of zeldaret/tww that completes
  the functions still missing, with AI-assisted decompilation (in its author's words). `game/` was
  imported from it; units that zeldaret has since matched are taken from zeldaret again.
- **[encounter/aurora](https://github.com/encounter/aurora)**: the GameCube SDK reimplemented over
  WebGPU (Dawn), which draws the game and reads the controllers on every platform, the Switch
  included (with encounter's Dawn fork for it).
- **[Dusklight](https://github.com/TwilitRealm/dusklight)** (TwilitRealm): the native port of a
  sibling game on Aurora; the model for this project's SDK layer, and CC0 helper code.
- **[BetterWW](https://github.com/WideBoner/betterww)** (WideBoner) and
  **[wwrando](https://github.com/LagoLunatic/wwrando)** (LagoLunatic; with brainfubar, MelonSpeedruns
  and JarheadHME): the options menu's "Calidad de vida" (quality of life) options are derived from
  their patches ([docs/QOL_PLAN.md](docs/QOL_PLAN.md)).
- **[Dolphin](https://dolphin-emu.org)**: its DSP HLE plays the game's audio (`native/dsp_hle/`, GPL).
- **[elliotttate/Wind-Waker-Recomp](https://github.com/elliotttate/Wind-Waker-Recomp)** and
  **[RecompCore](https://github.com/elliotttate/RecompCore)**: the static recompilation this work
  started from, and the DSP adapter.
- **[devkitPro](https://devkitpro.org)**, **[libnx](https://github.com/switchbrew/libnx)** and
  **[deko3d](https://github.com/devkitPro/deko3d)** with uam (whose shader compiler comes from
  **[Mesa](https://mesa3d.org)**): the Switch toolchain and its GPU API.
- **[nx-hbloader](https://github.com/switchbrew/nx-hbloader)**,
  **[hacBrewPack](https://github.com/TooTallNate/hacBrewPack)** and
  **[hactool](https://github.com/SciresM/hactool)**: the HOME-menu forwarder.

If you enjoy this port, the decompilation projects above are where the credit belongs. Every
component and its license: [THIRD_PARTY.md](THIRD_PARTY.md).

## How it was made: AI use

Be aware of this before you use or build on this repository:

- **This project's own code was written with AI.** Nearly all of the code outside `game/` (the SDK
  layer, the run harness, the Switch platform layer, patches, tools and scripts), the documentation
  and the commit messages were written by an AI coding agent, Anthropic's Claude through Claude
  Code. The human authors chose what to build, set the priorities, reviewed the code line by line,
  played and tested it on the Mac and on a real Switch, reported the bugs and decided what went in.
  Commits written with the agent say so in a `Co-Authored-By: Claude` line.
- **Part of the decompilation is AI-assisted too**: the functions snrubrm/tww completed (see
  above). The rest of `game/` is zeldaret's human work. If you want only human-written
  decompilation, use [zeldaret/tww](https://github.com/zeldaret/tww).
- **How it is checked**: human review of the code, line by line, plus builds on every platform, a
  regression suite of boot milestones and smoke tests, automated sweeps over every stage, room,
  actor, event, item and boss (also under AddressSanitizer), and play on hardware
  ([native/README.md](native/README.md)). Bugs can still slip through; reports are welcome.

## What you need

- **Your own legally obtained copy of the disc**: `GZLE01` (USA) or `GZLP01` (Europe) revision 0, as
  an uncompressed `.iso`. The build generates what it needs from it. The version is fixed at build
  time: the European disc needs the European build (below).
- **This repository contains no game assets, executables or data.** The binaries you build contain
  code generated from your disc: they are for your own use only; do not share them.
- **No release binaries are provided** for now, precisely because they carry headers generated
  from the disc compiled in.

## Build on the Mac (Apple silicon)

Requirements: Xcode command line tools, `brew install cmake ninja python` (Python 3.10 or newer)
and the network the first time.

```sh
git clone https://github.com/centollOS/SwitchWaker switchwaker && cd switchwaker
export COS_DISC=/path/to/GZLE01.iso          # every script and the game read the disc from here
native/tools/fetch_recompcore.sh             # ref/recompcore: Dolphin's DSP HLE (audio)
native/tools/gen_assets.sh                   # build/native-mac/assets/GZLE01: headers from your disc
cmake -S native -B build/native-mac -G Ninja
ninja -C build/native-mac switchwaker          # build/native-mac/switchwaker
build/native-mac/switchwaker                   # a 960x720 window
```

Details, run options and tests: [native/README.md](native/README.md). Full regression:
`native/tools/regress.sh`.

**The European disc** (`GZLP01`) is a separate build directory with `-DCOS_VERSION=3`
([docs/PAL_DISC_PLAN.md](docs/PAL_DISC_PLAN.md)); its language follows the system's (English, German,
French, Spanish or Italian), `COS_GAME_LANGUAGE=en|de|fr|es|it` or the options menu fixes one:

```sh
export COS_DISC=/path/to/GZLP01.iso
native/tools/gen_assets.sh --version GZLP01   # build/native-mac/assets/GZLP01
cmake -S native -B build/native-mac-eur -G Ninja -DCOS_VERSION=3 \
    -DCOS_ASSETS_DIR=$PWD/build/native-mac/assets/GZLP01
ninja -C build/native-mac-eur switchwaker
COS_BUILD_DIR=build/native-mac-eur native/tools/regress.sh   # the tools take the build directory
```

## Build on Linux (x86_64 or aarch64)

Requirements: clang (GCC is untested), CMake 3.28 or newer, Ninja, Python 3.10 or newer, git, and the
development headers SDL 3 needs for its video and audio backends; at run time a Vulkan driver
(any GPU's, or Mesa's). On Debian 13 / Ubuntu 24.04:

```sh
sudo apt install clang lld cmake ninja-build pkg-config python3 git zlib1g-dev \
    libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxfixes-dev libxi-dev libxss-dev \
    libxtst-dev libxkbcommon-dev libwayland-dev wayland-protocols libdecor-0-dev \
    libegl-dev libgl-dev libgles-dev libvulkan-dev libdrm-dev libgbm-dev \
    libasound2-dev libpulse-dev libpipewire-0.3-dev libudev-dev libdbus-1-dev libibus-1.0-dev \
    mesa-vulkan-drivers
```

Then, as on the Mac but in `build/native-linux`:

```sh
git clone https://github.com/centollOS/SwitchWaker switchwaker && cd switchwaker
export COS_DISC=/path/to/GZLE01.iso
native/tools/fetch_recompcore.sh
native/tools/gen_assets.sh --out "$PWD/build/native-linux/assets/GZLE01"   # absolute: the script works in build/decomp
CC=clang CXX=clang++ cmake -S native -B build/native-linux -G Ninja
ninja -C build/native-linux switchwaker        # build/native-linux/switchwaker
build/native-linux/switchwaker
```

Aurora draws with Vulkan, then OpenGL ES, then nothing (null) if neither works; `COS_BACKEND=opengl`
(or `vulkan`, `opengles`, `null`) asks for one first. Dawn and nod come as Aurora's prebuilt
packages, SDL 3 is built from source. The regression runs with
`COS_BUILD_DIR=build/native-linux native/tools/regress.sh` (the link census and the duplicate
symbol census are Mac-only and skipped). Headless (no display, no GPU, e.g. in a container):
`COS_ALLOW_CPU_ADAPTER=1 xvfb-run -a native/tools/run.sh title` uses Mesa's software Vulkan.

Fullscreen (Linux and the Mac): `COS_FULLSCREEN=1` starts fullscreen, and **F11** or **Alt+Enter**
switches between fullscreen and the window while the game runs.

## Build with Docker (any OS)

`scripts/docker/build.sh` builds the Linux binary and/or the Switch NRO entirely in containers, on
Linux, macOS, or Windows (in a WSL 2 shell, with Docker Desktop's WSL integration or Podman). The
host needs only bash, git and Docker or Podman; the disc is bind-mounted read-only and never
copied into an image.

```sh
scripts/docker/build.sh linux  --disc /path/to/GZLE01.iso   # build/native-linux/switchwaker
scripts/docker/build.sh switch --disc /path/to/GZLE01.iso   # build/switch-native/switchwaker.nro
scripts/docker/build.sh switch --disc /path/to/GZLP01.iso   # build/switch-native-eur/switchwaker-eur.nro
scripts/docker/build.sh all    --disc /path/to/GZLE01.iso --test   # both, plus headless checks
```

The Linux binary is built for the container's architecture, which is the host's (x86_64 on a PC,
aarch64 on Apple silicon); `--platform linux/amd64` builds the other one under emulation. The disc
decides the version (GZLP01: `build/native-linux-eur`, `build/switch-native-eur`). The asset
headers are generated once into `build/assets/GZLE01` (`build/assets/GZLP01`). Downloads stay between runs in the
repository's ignored `build/` and `ref/` folders (Aurora and its packages in
`build/native-linux/_deps`, the decompilation and its tools in `build/decomp-docker`, RecompCore in
`ref/recompcore`, Dawn's sources in `build/switch-native/_deps`)
and in the engine's image cache; the first Switch build takes an hour or more, later ones minutes.
`scripts/docker/build.sh --help` lists every option. On Windows, keep the clone inside the WSL file
system (for example `~/switchwaker`), not under `/mnt/c`: builds there are much slower.

## Windows (status)

There is no native Windows build yet; it is low priority. Windows users can build the Linux binary
(and run it under WSLg) or the Switch NRO with Docker, as above. What a native port would need, and
an estimate: [docs/WINDOWS.md](docs/WINDOWS.md).

## Continuous integration

`.github/workflows/ci.yml` checks what can be checked without a disc: scripts lint, Aurora, the SDK
layer and the run harness built and unit-tested on Linux x86_64 and aarch64, and the Switch build
images cached. It runs only when started by hand (Actions tab, "Run workflow"), to keep the
private repository's Actions minutes. The game itself builds without the disc in the runtime-assets
mode ([docs/RUNTIME_ASSETS.md](docs/RUNTIME_ASSETS.md): `gen_assets.sh --stubs`, `-DCOS_RUNTIME_ASSETS=ON`;
the data arrays are read from the player's disc at start-up), which the CI job also builds; the default
build still compiles the headers generated from your disc.

## Build for the Switch

**Players do not need to build**: the release downloads hold the NRO (built without the disc) and its
caches, one download per disc: `SwitchWaker-<version>-switch.zip` (USA, `switchwaker.nro`) and
`SwitchWaker-<version>-switch-eur.zip` (Europe), both installing `switch/switchwaker/switchwaker.nro`
(one version per SD card); players add their own disc ([INSTALL.md](INSTALL.md)). To build it yourself,
`scripts/switch/make_sd.sh --disc /path/to/GZLE01.iso` checks the disc, builds the NRO in containers and
lays out `build/sd/switch/` (NRO, caches, a copy of the disc) for the SD card.

On top of the above: Docker Desktop or Podman. `scripts/switch/build_native.sh` produces
`build/switch-native/switchwaker.nro` (the deko3d renderer; Dawn, Aurora and the shader cache are built in
a devkitPro container; `--runtime-assets` builds it without the disc; `--eur` builds
`build/switch-native-eur/switchwaker-eur.nro`, the European version).
Full guide: [docs/SWITCH_BUILD.md](docs/SWITCH_BUILD.md).

### Debug server (developers)

For development there is a debug server: from the computer, over the local network, you can
deploy a new build and restart the game without touching the console, follow the log as it is
written, take screenshots, press buttons and warp. It is **off by default**: players never need it
and the game opens no network port unless it is turned on in the options menu (Depuración >
"Servidor de depuración", at the next start). It has no password, so use it only on your own network.

```sh
echo <console ip> > build/switch_host.txt                                  # once; the log prints the address
scripts/switch/build_native.sh && scripts/switch/switchwaker_debug.py deploy # upload, check, restart
scripts/switch/switchwaker_debug.py log                                      # the log, live
scripts/switch/switchwaker_debug.py shot                                     # PNG of the next frame
scripts/switch/switchwaker_debug.py press A                                  # also hold, release, stick, warp
```

`deploy` restarts the game, so start it from the HOME-screen icon (forwarder). `deploy --eur` uploads the
European NRO as `switchwaker.nro` too; `deploy` refuses to replace the running game with the other region's
build unless `--force`. Every command and the
protocol: [docs/DEBUG_SERVER.md](docs/DEBUG_SERVER.md). It is the same server as SwitchWakerHD's.

## Install on the Switch

### What you need

- A Switch running custom firmware (Atmosphère) with the Homebrew Menu.
- The release download for your disc (`SwitchWaker-<version>-switch.zip` for USA: `switchwaker.nro`,
  `initial_pipeline_cache.db`, `initial_dksh_cache.bin`; `SwitchWaker-<version>-switch-eur.zip` for
  Europe: the European `switchwaker.nro` and the same two caches), or the same files from your own build
  (`build/switch-native/`, or `build/switch-native-eur/` whose `switchwaker-eur.nro` goes on the card as
  `switchwaker.nro`).
- Your disc as an **uncompressed** `.iso` (not RVZ, GCZ, CISO or NKit), renamed to `GZLE01.iso` (USA) or
  `GZLP01.iso` (Europe).
- About 1.6 GB free on the SD card (the disc is 1.4 GB; the shader caches grow to a few dozen MB).

### Copy the files

The SD card must end up like this (folder and file names exactly as shown):

```
sdmc:/switch/switchwaker/
├── switchwaker.nro                the game, the USA or the European version (one per card)
├── GZLE01.iso                     your disc (GZLP01.iso: the European one)
├── initial_pipeline_cache.db      the list of graphics pipelines the game uses
├── initial_dksh_cache.bin         their shaders, compiled for the Switch's GPU
└── native/                        created by the game: logs, saves, settings, caches
```

Either way works:

- **By hand**: put the SD card in the computer (or mount it over USB with hekate's
  *Tools → USB Tools → SD Card* or similar) and copy the four files into `switch/switchwaker/`.
- **Over USB (MTP)**, from the repository: `scripts/switch/push.sh --disc /path/to/GZLE01.iso`
  once (named after the disc's ID), then `scripts/switch/push.sh native` (the NRO and its caches;
  `native-eur` for the European build, pushed as `switchwaker.nro`) after every build.
  Every file is read back and checked. Needs `brew install libmtp` and USB file transfer enabled on
  the console (DBI, haze or similar). Details: [docs/SWITCH_BUILD.md](docs/SWITCH_BUILD.md).

Without `initial_dksh_cache.bin` the game still runs, but every shader is then compiled on the console
the first time it is needed (its draws skipped meanwhile), and the first hours show missing effects.

### Start the game

- Open the Homebrew Menu **in title mode**: hold **R** while starting any installed game, then pick
  **SwitchWaker** (**SwitchWaker EUR**: the European version). Opened from the album (applet mode)
  the game has far too little memory and will not run properly.
- Or install the HOME-screen icon (forwarder), which always starts it in title mode:
  build it with `scripts/switch/build_forwarder.sh` and install `switchwaker_forwarder.nsp` with
  DBI ([switch/forwarder/INSTALL.md](switch/forwarder/INSTALL.md)). It starts `switchwaker.nro`, whichever
  version it is.

### The first start: shaders

The Switch renderer is deko3d (since phase 6 of [docs/DEKO3D_MIGRATION_PLAN.md](docs/DEKO3D_MIGRATION_PLAN.md)):
the compiled shaders of every bundled pipeline come next to the NRO in `initial_dksh_cache.bin`, so
**there is no shader preparation**: the game starts in seconds, the first time too. A shader the file
lacks (a new effect, a mod) is compiled once in the background and kept in
`native/user/cache/dksh_local.bin`; its draw is skipped for a moment meanwhile.

The previous renderer, OpenGL ES on Mesa (`switchwaker_gl.nro`, "SwitchWaker (GL)"), was removed on
2026-10-09; [INSTALL.md](INSTALL.md), "Updating", lists the files it left on the SD card.

### Saves, settings and updates

- Saves (the memory card): `sdmc:/switch/switchwaker/native/user/USA/Card A`. Back up this folder.
- Settings from the options menu: `native/user/settings.ini`.
- To update, replace `switchwaker.nro`, `initial_pipeline_cache.db` and `initial_dksh_cache.bin`. Saves,
  settings and caches stay.
- Logs, if something goes wrong: `native/logs/`, one file per session named by its date and time
  (`switchwaker_<date>_<time>.log`); the newest is this run. Only the 10 most recent sessions are kept.
- If you used this port's earlier SD folder (`sdmc:/switch/centollos/`), rename it to
  `switchwaker` and rename `centollos.nro` to `switchwaker.nro`; the old path is no longer read.

## Options

- In-game options menu: **Minus (−)** on the Switch, **F1** (or L+R+Z) on the Mac and Linux. Saved to
  `native/user/settings.ini`.
- Button remapping: options menu > *Controles* (*Controls*): pick a GameCube button, press the controller
  button you want for it (two actions swap buttons); Minus cancels and can never be assigned.
  "Restaurar controles por defecto" puts them all back, as does deleting the `COS_PAD_` lines of
  `native/user/settings.ini`. On the Mac and Linux, Xbox controllers and GameCube adapters keep their
  usual mapping.
- Language: the options menu and the shader loading screen are in Spanish or English, following the
  console's language (on the Mac and Linux, `LANG`); `COS_LANG=es` or `COS_LANG=en` forces one.
- `COS_*` variables (environment on the Mac and Linux; on the Switch the options menu, and for
  developer variables the `[dev]` section of `native/user/settings.ini`):
  [switch/native/settings-dev.example.ini](switch/native/settings-dev.example.ini) and
  [native/README.md](native/README.md).
- HD textures (optional, a Dolphin-format pack you supply): [docs/HD_TEXTURES.md](docs/HD_TEXTURES.md).
- 16:9 widescreen: [docs/WIDESCREEN.md](docs/WIDESCREEN.md).

## Status

Boots and plays on the Mac and the Switch, with sound, controllers, memory-card saves and an
options menu. Played by hand mostly on the opening island and a few other areas; automated sweeps
run on the Mac over every stage and room, every actor, particle effect, model and screen, every event
of every stage, every item through its item-get demo, saves loaded back, every enemy fought and
every boss room, also under AddressSanitizer ([native/README.md](native/README.md), "Sweeps"). The Switch
does not yet hold a stable 30 fps everywhere. The Linux build boots to the same milestones and
passes the regression in a container with software Vulkan (aarch64); it has not been played on a
Linux desktop with a GPU yet.
Known issues: [docs/NATIVE_PORT_PLAN.md](docs/NATIVE_PORT_PLAN.md), "Known bugs".

## License

- The project's own code: **MIT** ([LICENSE](LICENSE)).
- `game/` (the decompilation): **CC0-1.0** ([game/LICENSE](game/LICENSE)).
- `native/dsp_hle/` (audio, over Dolphin's DSP HLE): **GPL-2.0-or-later**
  ([native/dsp_hle/LICENSE](native/dsp_hle/LICENSE)). Every build links it today, so **the
  resulting binaries are GPL**.
- Other components: [THIRD_PARTY.md](THIRD_PARTY.md). Contributing: [CONTRIBUTING.md](CONTRIBUTING.md).

## Disclaimer

Independent project, not affiliated with or endorsed by any video game company. Trademarks
mentioned or alluded to belong to their respective owners. No game content is included or
distributed.

---

## Authors

Pulpparty, depende3000, and the SwitchWaker contributors, with an AI coding agent (see "How it was
made: AI use"). Thanks to everyone behind the projects in "Standing on the shoulders of others".
