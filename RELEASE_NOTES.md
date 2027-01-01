# Rclone Lite 1.8.0

## Novedades — Explorador Pro

- **Pestañas en cada panel (hasta 8):** abre varias carpetas o remotos a la vez en el panel izquierdo o en el derecho con `+`, `Ctrl+T` o `Ctrl+W` para cerrar. Cada pestaña conserva su carpeta, selección e historial **Atrás / Adelante** propios. Las pestañas se recuerdan al cerrar y volver a abrir Rclone Lite.
- **Favoritos:** pulsa la **estrella** en la barra del panel (o `Ctrl+D`) para guardar o quitar la carpeta actual. Los favoritos aparecen en una barra de acceso directo encima de los paneles y se abren con un clic en el panel activo.
- **Paleta de comandos `Ctrl+K`:** busca y ejecuta acciones, salta a cualquier sección o remoto, ejecuta trabajos o simúlalos, ve a tus favoritos o lanza el mapa de ocupación sin tocar el ratón. Navegación con `↑`/`↓`, `Enter` y `Esc`. Los trabajos de sincronización conservan su **vista previa obligatoria** antes de ejecutarse.
- **Mapa de ocupación (Treemap):** pulsa **«Mapa»** junto al filtro de un panel (también en el menú derecho o en `Ctrl+K`) para ver qué carpetas y archivos ocupan más espacio en un rectángulo proporcional a su tamaño. Haz clic en una carpeta para entrar en ella al instante (sin volver a escanear), usa «Subir», consulta la lista de los elementos más grandes y pulsa **«Abrir en panel»** para navegar directamente ahí. El escaneo muestra progreso y se puede cancelar.
- **Navegación más rápida con caché:** las carpetas se guardan en caché durante unos segundos (más en Drive/OneDrive/Dropbox) con actualización silenciosa en segundo plano al volver a ellas. `Ctrl+F5` fuerza la actualización ignorando la caché y las operaciones que modifican archivos la invalidan automáticamente.
- **Columna Tipo y tamaños de carpetas:** nueva columna Tipo ordenable y botón **«Tamaños»** que calcula cuánto ocupa cada carpeta de primer nivel, con progreso y botón de cancelar.
- **Filtro instantáneo y búsqueda recursiva:** escribe en «Filtrar esta carpeta…» para filtrar al momento lo que ves; los archivos que quedan ocultos se desmarcan para que no los borres o muevas sin verlos. Pulsa `Enter` (o en el menú contextual) para **buscar en toda la carpeta y subcarpetas**; verás una barra con el progreso/resultados y el botón **«Volver a carpeta»**.
- **Menú contextual y Propiedades:** clic derecho sobre cualquier elemento para abrir, copiar/mover al otro panel, renombrar, eliminar, copiar enlace, ver **Propiedades y hash…** (cálculo bajo demanda de **MD5** y **SHA-1** con botón para copiar el hash) y **«Copiar comando rclone»** en PowerShell (copiar, simulación con `--dry-run` o listado de carpeta).

## Límites y notas de seguridad

- Los comandos de **«Copiar comando rclone»** se generan en formato **PowerShell** con comillas simples y escape seguro (pégalos en PowerShell o Terminal de Windows). Para comandos de copiar a destino, abre antes la carpeta de destino en el otro panel.
- Los tamaños de carpetas, búsquedas recursivas y mapas de ocupación recorren el árbol carpeta por carpeta con `lsjson` (no un único listado gigante sin progreso). Tienen topes de seguridad (200.000 archivos en tamaños/mapa y 100.000 resultados guardados en búsqueda) y muestran si el resultado quedó parcial. En remotos con miles de subcarpetas (como Google Drive) cada nivel implica peticiones a la nube y puede tardar o encontrar límites de peticiones del proveedor.
- El cálculo de hash consulta la huella al proveedor a través de rclone; si un backend no ofrece hash para ese archivo (por ejemplo, ciertos remotos cifrados o configuraciones sin suma remota), la app lo indica y no descarga el fichero por su cuenta.
- Las pestañas y favoritos se guardan en `explorer.json` junto al resto de datos locales en `%APPDATA%\RcloneLite`, sin cambiar el formato de tus trabajos ni de la cola.

## Actualización

Rclone Lite **1.7.0** y **1.6.x** detectan esta versión al arrancar (con «Actualizaciones» activado en Ajustes, unos segundos después de abrir la app). La instalación se hace sobre la versión anterior, conserva tus datos y reabre Rclone Lite automáticamente.

Si ya tienes la aplicación abierta desde antes de publicar esta versión, abre **Ajustes → Buscar actualizaciones** para instalarla ahora.

También puedes descargar `RcloneLite-Setup-1.8.0.exe` e instalarlo manualmente. Tus datos permanecen en `%APPDATA%\RcloneLite`.

El instalador es x64 para Windows 10/11 y no está firmado, por lo que SmartScreen podría mostrar un aviso.

- Código original bajo licencia MIT; consulta `installer/LICENSES.txt` para licencias de terceros.
- Creado por Gonzalo Cruz Núñez.
