# Rclone Lite 1.7.0

## Novedades

- **Trabajos simultáneos (de 1 a 8):** ya no hace falta esperar a que termine una transferencia para empezar otra. Puedes ejecutar varias operaciones distintas a la vez (2 por defecto) con límite global coordinado también con los trabajos programados en segundo plano.
- **Cola de trabajos mejorada:** botón **Pausar cola / Reanudar cola** (las tareas en marcha siguen, las pendientes esperan), orden de cola por prioridad y cancelación individual o de todas las tareas desde el panel inferior.
- **Motor en segundo plano (`rclone rcd`) opcional:** Rclone Lite puede mantener un demonio local de rclone restringido a tu equipo (`127.0.0.1` con autenticación aleatoria) para ejecutar tareas compatibles de forma asíncrona y mostrar su velocidad y progreso. Puedes desactivarlo en **Ajustes → Motor rclone**.
- **Límite de velocidad en vivo:** desde el panel de transferencias puedes cambiar el límite de ancho de banda del motor en segundo plano sin reiniciar las tareas que están dentro de él.
- **Descarga verificada de rclone desde Ajustes:** botón opcional para descargar `rclone v1.76.0` directamente de `downloads.rclone.org`, verificar su suma **SHA-256** oficial y usarlo con un clic, sin pisar tu `rclone.exe` ni la ruta manual que configures.
- **Perfil de `rclone.conf` alternativo y cifrado de configuración:** elige otro archivo `rclone.conf` en Ajustes y protege el archivo de configuración de rclone con contraseña (`rclone config encryption`), con desbloqueo por sesión y opción de guardar la contraseña cifrada con DPAPI de Windows para trabajos en segundo plano.
- **Robustez en segundo plano:** los trabajos de la app y los del Programador de tareas de Windows coordinan el máximo de tareas simultáneas mediante mutexes que Windows recupera automáticamente si un proceso se cierra de golpe. El almacén local guarda con bloqueo entre procesos y fusión para no perder historial ni estados.

## Límites

- Para proteger exactamente lo que ya hacía la app, las **simulaciones (vista previa)**, la **sincronización bidireccional**, los ficheros sueltos, las selecciones con listas de archivos, las tareas con **límite de velocidad propio**, los parámetros extra personalizados y las transferencias con **Google Drive optimizado** se ejecutan en modo directo (proceso `rclone` independiente), aunque también pueden correr en paralelo entre ellas.
- El límite de velocidad **en vivo** aplica a las tareas que corren dentro del motor en segundo plano (`rcd`), no a las que corren en procesos CLI independientes; estas conservan el límite que tenían al iniciarse.
- Un archivo de configuración `rclone.conf` alternativo es un ajuste global de la app y solo se cambia cuando no hay transferencias ni montajes activos. Los trabajos guardados que usen nombres de remotos inexistentes en ese `.conf` fallarán hasta que esos remotos existan.
- La contraseña del `.conf` cifrado solo se guarda para trabajos en segundo plano si activas explícitamente la casilla correspondiente en Ajustes. Si olvidas la contraseña de un `.conf` cifrado no hay forma de recuperarlo.

## Actualización

Rclone Lite **1.6.0** detecta esta versión automáticamente al arrancar (con «Actualizaciones» activado en Ajustes, unos segundos después de abrir la app) y la instala cerrando y reabriendo el programa. Desde una app ya abierta puedes pulsar **Ajustes → Buscar actualizaciones**.

También puedes descargar `RcloneLite-Setup-1.7.0.exe` e instalarlo sobre la versión anterior. Tus datos, trabajos e historial permanecen en `%APPDATA%\RcloneLite`.

El instalador es x64 para Windows 10/11 y no está firmado, por lo que SmartScreen podría mostrar un aviso.

- Código original bajo licencia MIT; consulta `installer/LICENSES.txt` para licencias de terceros.
- Creado por Gonzalo Cruz Núñez.
