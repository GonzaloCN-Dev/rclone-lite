# Hito 2 — Explorador Pro I (pestañas, caché, búsqueda, Ctrl+K, Treemap y menú contextual) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task inline with TDD, followed by one fresh-context reviewer subagent over the whole branch. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Publicar Rclone Lite **1.8.0** con explorador Pro: hasta 8 pestañas independientes por panel (persistidas, historial atrás/adelante), favoritos, caché de directorios con TTL y *stale-while-revalidate* sin mezclar resultados entre pestañas, columna Tipo, tamaños de carpetas bajo demanda, filtro en carpeta y búsqueda recursiva segura, paleta de comandos `Ctrl+K`, Treemap interactivo de ocupación del remoto y menú contextual con «Copiar comando rclone», Propiedades y hash bajo demanda.

**Architecture:** Toda la lógica reutilizable vive en módulos C++ puros sin Slint en `src/vfs.h/.cpp` (caché con mutex, historial por pestaña, filtro, recorrido BFS por carpeta inyectable y cancelable, agregador de hijos de treemap y layout squarified, comandos fuzzy de la paleta, quoting PowerShell/CMD, helpers de ruta para búsquedas) y persistencia JSON de `explorer.json` (`src/explorer_store.h/.cpp`). `controller.cpp` solo adapta estado por pestaña (`TabSet` de 2 lados, búsqueda por `tab_id` en callbacks asíncronos) y mantiene los bindings existentes `left-*`/`right-files` apuntando a la pestaña activa. Overlays nuevos en Slint (`ui/palette.slint`, `ui/treemap.slint`, `ui/explorer_extras.slint`) montados al final de `ui/app.slint` como modales a pantalla completa.

**Tech Stack:** C++20, Slint 1.19.0 (`winit-software`), nlohmann/json 3.12.0, rclone CLI (`lsjson`, `hashsum`) ya probado, CMake/Ninja con Build Tools 2022 + Rust en `%USERPROFILE%\.cargo\bin`, GitHub CLI `gh`.

**Spec:** `docs/superpowers/specs/2026-12-31-rclone-viewer-esteroides-design.md` (sección 5 para BFS/treemap y sección 7 **Hito 2**).

## Global Constraints

- Windows 10/11 x64, interfaz nueva en español, fuentes UTF-8 (`Get-Content -Encoding utf8` o herramientas `read`/`edit`).
- **Compatibilidad de datos:** `jobs.json`/`settings.json`/`queue.json` no cambian de formato; las pestañas y favoritos van en archivo nuevo `%APPDATA%\RcloneLite\explorer.json` opcional (ausente o corrupto → pestañas por defecto sin romper el arranque).
- Ningún módulo enlazado a `RcloneLiteLogicTests` puede incluir `slint.h` ni llamar a `controller.cpp`. `src/vfs.cpp` y `src/explorer_store.cpp` son puros y se compilan en `RcloneLite` y en `RcloneLiteLogicTests` (y `explorer_store.cpp` o funciones puras JSON deben añadirse a cualquier target que las use — para evitar errores de enlace solo se usan desde `vfs.cpp`/`explorer_store.cpp` puros y `controller.cpp` en la app).
- **Aislamiento por pestaña:** cualquier operación asíncrona de paneles (`load`, búsqueda, tamaños) captura `(side, tab_id, gen)` y en `post(...)` busca la pestaña por `tab_id`; si la pestaña fue cerrada descarta el resultado. Solo actualiza `Backend.left-*`/`right-*` si esa pestaña sigue siendo la activa en su lado.
- **Seguridad con filtros y búsquedas:** al filtrar en carpeta, `p.selected` se intersecta con las filas visibles para no borrar/mover archivos ocultos sin verlos. En modo resultados recursivos `Entry.name` es **ruta relativa desde la raíz de búsqueda** (`sub/a.txt`), por lo que `entry_join(p, e.name)` da la espec remota completa correcta; el modo búsqueda se desactiva al navegar (`navigate`), cambiar pestaña activa sin afectar a las demás, o pulsar «Volver a carpeta».
- Todo recorrido recursivo (tamaños, búsqueda, treemap) usa **BFS de `Rclone::list` por carpeta no recursiva** (nunca `lsjson -R` que no da progreso parcial), con tope máximo de entradas (`kMaxWalkEntries = 200000`), conjunto de carpetas visitadas, cancelación por `std::atomic<bool>` y progreso real.
- Todos los bucles de espera en tests son **acotados**. Ante fallo de stub en un test, fallar con `test_require` y liberar hilos sin bucles infinitos.
- Build local:
  - Compilación app: `cmd /c C:\Users\GonzaloCN\AppData\Local\Temp\opencode\app-build.bat` (ya existe del Hito 1; redirigir salida a log para leer errores limpiamente).
  - Compilación + tests con rclone real: `cmd /c C:\Users\GonzaloCN\AppData\Local\Temp\opencode\test-all.bat` (usa `RCLONE_EXE=C:\Users\GonzaloCN\AppData\Local\Temp\opencode\tools\rclone.exe`, que sigue en disco; verificar primero `Test-Path` y si no existe descargarlo otra vez verificando SHA-256).
  - Al añadir `.cpp` nuevos a `CMakeLists.txt` ejecutar `test-all.bat cfg` (reconfigura CMake explícitamente — gotcha `build.bat`).
  - Verificación final de release: `C:\Users\GonzaloCN\AppData\Local\Temp\opencode\verify-release.bat` (reconfigura, compila Release, `ctest` con rclone real y `RCLONE_LITE_TEST_TASK_SCHEDULER=1`, y construye el instalador Inno Setup).
- Commits con `git -c user.name="Gonzalo Cruz Nuñez" -c user.email="360554888+GonzaloCN-Dev@users.noreply.github.com" commit ...`. Trabajo en rama `feat/hito2-explorer-pro-i-1.8.0`. Push mediante `git -c credential.helper= -c 'credential.helper=!f() { echo username=x-access-token; echo "password=$GIT_TOKEN"; }; f'` con `$env:GIT_TOKEN = gh auth token` (evita GCM antiguo, no escribe tokens en `.git/config`).

## Review Focus

1. **Resultados tardíos de pestañas cerradas o inactivas:** si la pestaña A lanza `list` o búsqueda y el usuario cambia a la pestaña B (o cierra A), la respuesta de A solo debe tocar el estado/modelo de A y jamás sobreescribir los modelos `left-files`/`right-files` visibles de B. (Pin: test unitario del localizador de pestañas por `tab_id` + test de callback descartado en `controller.cpp` revisado; estructura `TabCollection` pura en `vfs.h` con `find_tab_by_id`.)
2. **Borrar/mover archivos ocultos por un filtro o con rutas relativas de búsqueda:** al aplicar texto de filtro la selección oculta debe limpiarse; en modo búsqueda recursiva `Entry.name` debe ser ruta relativa que `join_path(root, name)` resuelva exactamente al fichero real (nunca nombre suelto que apunte a la raíz equivocada). (Pin: tests unitarios de `filter_entries` intersección y de construcción de `Entry` relativo en BFS.)
3. **Treemap degenerado o gigante:** 0 archivos, todos tamaño 0, 1 solo fichero, 200.000 ficheros, rutas con caracteres raros o profundidad grande. Debe producir rectángulos dentro del contenedor, sin solaparse, agrupando la cola en «Otros» y sin NaN. (Pin: tests unitarios de geometría y casos límite de `squarify_layout`.)
4. **Inyección en «Copiar comando rclone»:** nombres con comillas simples/dobles, `$`, `&`, `;`, espacios y rutas con `:` deben escaparse de modo que al pegar en PowerShell o CMD no ejecuten comandos extra ni pierdan argumentos. (Pin: tests unitarios exhaustivos de `quote_ps_arg`/`quote_cmd_arg`.)
5. **Caché y permisos de concurrencia:** la caché se usa desde varios hilos `spawn` a la vez (`std::mutex` interno obligatorio), y las invalidaciones tras borrar/copiar/renombrar deben impedir que al volver a una carpeta aparezca como si no hubiera pasado nada pese a TTL alto. (Pin: tests unitarios concurrentes de `DirCache` desde varios hilos e invalidación por clave/prefijo.)

---

### Task 1: Módulo puro `vfs` I — caché de directorios, historial por pestaña, filtro y persistencia `explorer.json`

**Files:**
- Create: `src/vfs.h`, `src/vfs.cpp`
- Create: `src/explorer_store.h`, `src/explorer_store.cpp`
- Create: `tests/vfs_cache_tests.cpp` (`void run_vfs_cache_tests()`)
- Modify: `tests/test_assert.h` (declarar `run_vfs_cache_tests()`), `tests/logic_tests.cpp` (llamarlo)
- Modify: `CMakeLists.txt` (añadir `src/vfs.cpp` y `src/explorer_store.cpp` a `RcloneLite` y `RcloneLiteLogicTests`; `tests/vfs_cache_tests.cpp` a `RcloneLiteLogicTests`)

**Interfaces (en `namespace rl`):**
- En `src/vfs.h`:
  - `int64_t default_dir_ttl_ms(const std::string &remote_type)` → local (`""`/`"local"`) `2000`; `"drive"` `60000`; `"onedrive"`/`"dropbox"` `60000`; resto `20000`.
  - `class DirCache` (thread-safe con `std::mutex` interno):
    - `void put(const std::string &key, std::vector<Entry> entries, int64_t now_ms);` (incrementa/genera `seq` de versión interna y guarda `time_ms`, `entries`).
    - `enum class CacheState { miss, fresh, stale };`
      `struct Lookup { CacheState state = CacheState::miss; std::vector<Entry> entries; };`
      `Lookup lookup(const std::string &key, int64_t now_ms, int64_t ttl_ms) const;` (`miss` si no existe; `fresh` si `now_ms - time_ms < ttl_ms`; `stale` si `>= ttl_ms`; `ttl_ms <= 0` siempre `stale` salvo miss).
    - `void invalidate(const std::string &key);`
    - `void invalidate_prefix(const std::string &prefix);` (invalida `key == prefix` o `key.rfind(prefix + "/", 0) == 0`).
    - `void clear();`
  - `struct Location { std::string remote, path; };`
    `struct NavHistory { std::vector<Location> back, forward; void push(const Location &cur); bool go_back(const Location &cur, Location &out); bool go_forward(const Location &cur, Location &out); };` (`push` hace push de `cur` en `back`, limpia `forward`, tope 100 borrando las más antiguas; `go_back` mueve el último de `back` a `out` y mete `cur` en `forward`; devuelve false si vacío).
  - `bool name_matches_text(const std::string &name, const std::string &query)` → `true` si `trim(query)` está vacío; si no, cada palabra separada por espacios debe aparecer como subcadena (comparación case-insensitive ASCII `lower` propia en `vfs.cpp`) en `name`.
  - `std::vector<Entry> filter_visible_entries(const std::vector<Entry> &all, const std::string &query, std::set<std::string> &selected_names)` → devuelve copia de `all` cuyos `name` cumplen `name_matches_text` y **además** deja en `selected_names` únicamente nombres presentes en la lista filtrada (seguridad anti-borrado oculto).
  - `std::string entry_type_label(const std::string &name, bool is_dir)` → `"Carpeta"` si `is_dir`; si tiene extensión tras el último `'.'` que no sea el primer carácter (`".gitignore"` no cuenta como extensión, `"a.tar.gz"` → `"GZ"`, `"foto.JPG"` → `"JPG"`) devuelve extensión en mayúsculas (máx. 8 chars), si no `"Archivo"`.
  - `std::string short_tab_title(const std::string &remote, const std::string &path)` → etiqueta compacta: si `remote` no vacío y `path` vacío → `remote + ":"`; si `remote` no vacío → último segmento de carpeta de `path` (o `remote + ":…"` si `path` acaba en barra); si `remote` vacío y `path` vacío → `"Unidades"`; si local → último segmento (`C:` para `C:/`).
- En `src/explorer_store.h`:
  - `struct FavoriteItem { std::string label, remote, path; };`
  - `struct SavedTab { std::string remote, path; };`
  - `struct ExplorerSavedState { std::vector<SavedTab> left_tabs, right_tabs; int left_active = 0, right_active = 0; std::vector<FavoriteItem> favorites; };`
  - `nlohmann::json explorer_state_to_json(const ExplorerSavedState &s)` y `bool explorer_state_from_json(const nlohmann::json &j, ExplorerSavedState &out)` (valida tipos; limita a máx. 8 pestañas por lado conservando orden y ajusta `left_active`/`right_active` a rango válido `[0, size-1]`; si un lado queda sin pestañas añade 1 por defecto (`path` vacío local o heredada — `SavedTab{"", ""}`); filtra favoritos con `label` no vacío).
  - Persistencia en disco (usa `Store::data_dir()` de `store.h` y nombres `.tmp.<pid>` + `MoveFileExW`):
    - `bool load_explorer_state(ExplorerSavedState &out)` → lee `explorer.json` con `std::ifstream`; si no existe devuelve defaults (`left_tabs = {{"", ""}}`? Mejor default izquierdo `{"", user_profile}` se fija en `controller` al no haber estado guardado — aquí si no existe devuelve `false` para que `controller` use sus pestañas por defecto actuales); si existe y parsea OK devuelve true.
    - `bool save_explorer_state(const ExplorerSavedState &s)` → escribe `explorer.json` atómico.

- [ ] **Step 1: Escribir tests que fallan en `tests/vfs_cache_tests.cpp`**
  - TTL: `default_dir_ttl_ms("") == 2000`, `"drive" == 60000`, `"s3" == 20000`.
  - `DirCache`: `put("k", {e1}, 1000)` → `lookup("k", 1500, 1000)` es `fresh` con `e1`; `lookup("k", 2000, 1000)` es `stale` pero devuelve `e1`; `lookup("k2", ...)` es `miss`. `invalidate("k")` → `miss`. `invalidate_prefix("drive:a")` invalida `"drive:a"` y `"drive:a/sub"` pero NO `"drive:ab"`.
  - Concurrencia de `DirCache`: 4 hilos haciendo `put`/`lookup`/`invalidate` 2000 veces en 50 claves sin fallo (tampoco crash de data race; compilar tests ya usa `/EHsc` — si se quisiera comprobar race no hace falta TSAN en CI, basta sin corrupción y conteos coherentes).
  - `NavHistory`: `push({r1,p1})` desde cur `L0` → `go_back(L1, out)` devuelve `true` y `out == L0`, luego `go_forward(L0, out)` devuelve `true` y `out == L1`, `go_back` en vacío false tras consumir. Tras `go_back` y hacer `push` nuevo se limpia `forward`. Tope `back` de 100 comprobado metiendo 120.
  - Filtro: `all` con `"foto verano.jpg"`, `"foto invierno.png"`, `"notas.txt"`; query `"FOTO png"` deja solo `"foto invierno.png"` y reduce `selected` que incluía `"notas.txt"` a vacío.
  - `entry_type_label` y `short_tab_title` casos representativos.
  - Round-trip `explorer_state_to_json`/`explorer_state_from_json`: 10 pestañas izq → 8 almacenadas y `active` ajustado en rango; arrays vacíos → 1 pestaña por defecto; favoritos conservados. Y `save_explorer_state` + `load_explorer_state` en `APPDATA` temporal aislado (guard restaurando `APPDATA` original al salir — patrón `AppDataGuard` de `store_mp_tests`).
- [ ] **Step 2: Compilar con `test-all.bat cfg` y comprobar fallo** (stubs con valores incorrectos o link).
- [ ] **Step 3: Implementar `vfs.h/.cpp` y `explorer_store.h/.cpp`** (stubs primero para ver fallo de assert en rojo como hicimos en H1).
- [ ] **Step 4: Ejecutar `test-all.bat` → `100% tests passed`.**
- [ ] **Step 5: Commit** `feat: add pure directory cache, tab history, filters and explorer state store`

---

### Task 2: BFS por carpeta inyectable, layout Treemap squarified, fuzzy de paleta y quoting CLI

**Files:**
- Modify: `src/vfs.h`, `src/vfs.cpp` (añadir las interfaces siguientes)
- Create: `tests/vfs_algo_tests.cpp` (`void run_vfs_algo_tests()`)
- Modify: `tests/test_assert.h`, `tests/logic_tests.cpp`, `CMakeLists.txt` (añadir test a `RcloneLiteLogicTests`)

**Interfaces (en `namespace rl`):**
- `using ListDirFn = std::function<std::optional<std::vector<Entry>>(const std::string &spec, std::string &err)>;`
  `struct WalkProgress { int64_t dirs_visited = 0, files_seen = 0, bytes_seen = 0; };`
  `struct WalkResult { std::vector<Entry> files; std::map<std::string, int64_t> top_dir_bytes; int64_t dirs_visited = 0; bool cancelled = false, truncated = false; int64_t total_bytes = 0; };`
  - `Entry` de `WalkResult.files`: campos copiados de `Entry` original **excepto `name`**, que en resultados de búsqueda/contenido recursivo es la **ruta relativa POSIX** respecto a `root_spec` (`"sub/carpeta/a.txt"` — implementar con `parent_rel` relativo de cada carpeta en la cola BFS, sin duplicar barras). Para carpetas no se incluyen en `files` (solo ficheros; documentar).
  - `WalkResult bfs_walk_files(const std::string &root_spec, const ListDirFn &list_fn, const std::function<bool(const std::string &name)> &keep_name, size_t max_files, const std::atomic<bool> *cancel, const std::function<void(const WalkProgress &)> &on_progress = {});`
    - BFS con `std::deque<std::pair<std::string, std::string>>` (spec completo, ruta relativa) y `std::set<std::string> visited` de specs normalizados (si `root_spec` termina en `/` quitarla salvo raíz local para clave visited; `join_path` de `rclone.h` ya existe).
    - Cada llamada `list_fn(spec, err)`: si devuelve `nullopt` (error al leer una subcarpeta — p. ej. permiso denegado) **no aborta todo el recorrido**, sigue con las siguientes carpetas de la cola (subcarpeta simplemente queda sin contabilizar o anotar contador `errors`? Mantener simple: omite esa rama y continúa; para la raíz `root_spec` si falla `list_fn` también devuelve resultado vacío con `dirs_visited = 0` para que la UI muestre error propio mediante `list_fn` previo o estado).
    - `keep_name(name)` filtra qué ficheros se guardan en `files` (para búsqueda), mientras `top_dir_bytes` y `total_bytes`/`files_seen` se calculan sobre **todos los ficheros visitados** (para tamaños). Para uso de búsqueda se puede ignorar `top_dir_bytes`.
    - Agrupación en `top_dir_bytes`: la clave es el nombre (o relativa primer segmento) del **directorio hijo inmediato de `root_spec`** bajo el que está el fichero — para ficheros directos en la raíz no añaden a `top_dir_bytes`. Así un único BFS calcula tamaños de todas las carpetas de primer nivel.
    - Tope `max_files` aplica al número de ficheros **guardados en `files`**? Para tamaños con `keep_name` todo-true también limitar al número total de ficheros visitados (`files_seen >= max_files`) para no recorrer sin límite árboles gigantes → marcar `truncated = true` y parar BFS limpio (procesar de la cola solo hasta que se alcance tope o cancel).
- Treemap:
  - `struct TreeItem { std::string label, rel_path; int64_t size = 0; bool is_dir = false; };`
    `struct TreeCell { std::string label, rel_path; float x = 0, y = 0, w = 0, h = 0; int64_t size = 0; bool is_dir = false; int shade = 0; };`
  - `std::vector<TreeItem> tree_children_for_prefix(const std::vector<Entry> &walk_files, const std::string &focus_rel);` — `walk_files` tiene `name` = ruta relativa completa del fichero desde la raíz del escaneo y `size`. `focus_rel` vacío = raíz del escaneo; si no vacío normalizado sin `/` final con sufijo lógico. Para cada fichero que esté directamente bajo `focus_rel` → `TreeItem` fichero (`label` = nombre suelto, `rel_path` = ruta relativa fichero); para cada subcarpeta inmediata bajo `focus_rel` → una sola `TreeItem` carpeta (`label` = nombre subcarpeta, `rel_path` = `focus_rel + "/" + sub`, `size` = suma de bytes de todos los ficheros bajo `focus_rel + "/" + sub + "/"`). Ignora ficheros con `size < 0` (trátalos como 0).
  - `std::vector<TreeCell> squarify_layout(const std::vector<TreeItem> &items, float x, float y, float w, float h, size_t max_cells = 1100);`
    - Implementar algoritmo *squarified treemap* clásico (Bruls, Huizing, van Wijk): ordenar descendente por `size`, filtrar `size <= 0` (si tras filtrar queda vacío devolver `{}`), agrupar si supera `max_cells` en un `TreeItem` `"Otros (N)"` con suma de bytes de la cola y `is_dir = false`. Algoritmo de filas: construir fila mientras la peor razón de aspecto de la fila mejora o empata (`worst_aspect(row, side_len)`), luego recortar sub-rectángulo y repetir con `remaining`. Asignar `shade = index % 8`. Garantizar todos los rectángulos dentro de `[x, x+w]×[y, y+h]` (por construcción y redondeo final `float` sin escapar límites usando `std::min` de restos).
- Paleta (`Ctrl+K`):
  - `struct CommandItem { std::string id, title, hint; int priority = 0; };`
  - `int fuzzy_score(const std::string &query, const std::string &title)` → `-1` si no casa; consulta vacía devuelve `0`; coincidencia por prefijo obtiene bonus fuerte (`1000 - len`), subcadena sin ser prefijo bonus medio (`500 - pos`), y subsecuencia en orden por caracteres (`f` `z` en `favoritos` casa) con puntuación base (`100 - (span_penalty)` y que cuente más letras consecutivas). Comparación case-insensitive. Para Hito 2 subcadena + tokens multi-palabra basta además de subsecuencia — elegir regla simple documentada: todas las palabras de `query` deben aparecer como subcadena en `title` (o `hint` en otro parámetro? Mantener `fuzzy_score(query, title)` que exija cada palabra de `query` en orden o cualquier posición en `title` → subcadena da `500`/`1000`; si alguna palabra no está como subcadena intentar subsecuencia de caracteres de esa palabra en `title`, si falla devuelve `-1`). Tests fijan comportamiento concreto (prefijo > subcadena > subsecuencia).
  - `std::vector<CommandItem> rank_commands(const std::vector<CommandItem> &all, const std::string &query, size_t max_results = 40);` — filtra por `fuzzy_score >= 0` evaluando `title + " " + hint` para tokens de búsqueda pero puntúa por `title`? Simpler: score sobre `title`, desempate por `priority` mayor primero y orden alfabético; devuelve hasta `max_results`.
- Comandos rclone copiables:
  - `std::string quote_ps_arg(const std::string &s)` → PowerShell comillas simples: envolver en `'` y duplicar cada `'` interna (`'` → `''`). Así `$`, `` ` ``, `&` quedan literalmente protegidos.
  - `std::string quote_cmd_arg(const std::string &s)` → CMD comillas dobles con escape de `"` como `\"` para la capa de parsing de rclone y carets para metacaracteres CMD fuera o dentro? Para CMD `cmd /c` dentro de comillas `&` y `|` están protegidos, pero `"` dentro de comillas rompe el grupo: escapar `"` internas como `\"` y duplicar también cuidado `cmd` — mejor usar para CMD reglas estándar `CommandLineToArgvW` (`\` antes de `"` y `\\` al final) y `%` duplicado como `%%` (previene expansión de variables CMD `%PATH%`!) — documentar y testear que `quote_cmd_arg("100% listo")` devuelve `"\"100%% listo\""` (en `.bat`/CMD interactivo `%%` evita expansión? En CMD interactivo `%var%` expande mientras que `%%` deja literal `%`? En CMD interactivo `echo "100%%"` imprime `100%%` literalmente! **Importante:** para CMD interactivo se usa escape de `^` en caracteres `&|^<>` fuera o `%` como `%` solo protegido evitando `%var%` consecutivo — simplificar ofreciendo **solo formato PowerShell** en el botón principal «Copiar comando (PowerShell)» y además opción de «Copiar ruta remota», eliminando quoting CMD complejo de Hito 2? El spec pide copiar comando equivalente PowerShell y CMD a elección. Implementar CMD estándar documentando que el script está pensado para pegar en terminal: en PowerShell usamos `'` simples (perfecto y seguro también al copiar y ejecutar `.ps1`); para CMD usar `^` antes de `&`, `|`, `<`, `>`, `^` y comillas dobles envolventes sin tocar `%` ni doblarlas (`"` → `\"` — en CMD `\"` fuera de grupo... use `^"` dentro de comillas dobles? Regla práctica CMD documentada: comillas dobles envolviendo y cada `"` interna como `""` (doble comilla) que CMD interpreta bien en la mayoría de comandos? No universal).
    **Ruling de simplicidad segura:** proveer en Hito 2 `"Copiar comando rclone (PowerShell)"` con `quote_ps_arg` **100 % determinista y segura**, más `"Copiar comando rclone (.bat / CMD)"` usando `quote_cmd_arg` que envuelve en comillas dobles y escapa caracteres de shell CMD (`&`, `|`, `<`, `>`, `^`, `%`) mediante `^` fuera de las comillas no es posible dentro de comillas → solución real CMD: **no envolver si no hay espacios y escapar con `^`**, y si hay espacios envolver en `"..."` protegiendo solo `"` internas como `\"` y avisando en la función de test que `&` dentro de `"..."` ya es literal en CMD (`&` dentro de comillas NO se interpreta en CMD — comprobado: en CMD `echo "a&b"` no rompe comando). Para `%` en CMD interactivo duplicar `%` → `%%` solo se usa en `.bat`; para pegar en consola CMD `"%PATH%"` expandiría si cierra y abre comillas. Restricción limpia y honesta: `quote_cmd_arg` envuelve en comillas dobles, duplica `"` internas (`"` → `""`) y escapa `%` como `^%`? En CMD `^` no escapa `%` (expansión de `%` ocurre antes que `^`!). **Por tanto ofrecer solo botón PowerShell en UI** y dejar `quote_cmd_arg` fuera de alcance H2 para no entregar un escape CMD sutilmente inseguro. Decisión registrada en plan y en UI: un único comando principal **«Copiar comando rclone (PowerShell)»** con `quote_ps_arg` (PowerShell es shell por defecto en Windows 10/11 y nuestro README compila con comandos `powershell`). Menos botones, cero escapes dudosos.)
  - `std::string build_ps_rclone_command(const std::string &exe, const std::string &config_path, const std::string &verb, const std::string &src, const std::string &dst, bool dry_run = false, const std::string &extra_args_ps = "")` → produce `& <exe_ps> <verb_ps> <src_ps> [<dst_ps>] --config=<...> [--dry-run]`? En PowerShell argumentos `--config=...` van sin comillas o entre comillas si tienen espacios: usar `--config` y valor separado `quote_ps_arg(config_path)` para evitar `--config=C:\Mi Carpeta` mal tokenizado (¡`quote_ps_arg` de `"--config=" + path` con espacios pone comillas alrededor de todo `'--config=C:\Mi Carpeta'` — en PowerShell `'--config=...'` funciona como un solo argumento string `--config=...`, válido para rclone!). Comprobar: en PowerShell `rclone copy 'src' 'dst' '--config=C:\mi conf'` pasa `args[2] = "--config=C:\mi conf"` — rclone (Go/Cobra) parsea `--config` con `=` correctamente. Bien.

- [ ] **Step 1: Escribir tests en `tests/vfs_algo_tests.cpp`**
  - **BFS con mock de árbol en memoria:** árbol raíz `drive:root` con fichero `raiz.txt` (100 B), carpeta `A` con `a1.txt` (200 B) y subcarpeta `Sub` con `s1.txt` (300 B), carpeta `B` con `b1.log` (50 B), y ciclo lógico (dos rutas lógicas distintas no deberían ciclar por specs únicos; test de `max_files = 2` devuelve `truncated == true` y `files.size() <= 2`). `keep_name` que solo conserve `.txt` devuelve ficheros `A/a1.txt`, `A/Sub/s1.txt`, `raiz.txt` (3 ficheros `.txt`) con `name` relativo exacto (`"A/Sub/s1.txt"`), mientras `total_bytes` incluye los bytes de `b1.log` o al menos los procesados y `top_dir_bytes["A"] == 500` (200 + 300) y `top_dir_bytes["B"] == 50`.
  - BFS cancelación: `cancel` se activa tras el primer `on_progress` → devuelve `cancelled == true` rápidamente. `list_fn` devolviendo `nullopt` para subcarpeta `"A/Sub"` no aborta el resto del árbol (`B/b1.log` y `A/a1.txt` siguen procesados).
  - **Búsqueda recursiva integración con `join_path`:** para cada fichero devuelto en modo búsqueda, `join_path(root_spec, f.name)` coincide con la ruta original del árbol (`drive:root/A/Sub/s1.txt`).
  - `tree_children_for_prefix`: sobre ficheros con rutas `"a.txt"` (10), `"sub/x.bin"` (20), `"sub/deep/y.bin"` (30), `"sub2/z.bin"` (5) → para `focus_rel = ""` devuelve 3 ítems (`a.txt` 10, `sub` 50 dir, `sub2` 5 dir); para `focus_rel = "sub"` devuelve `x.bin` 20 y `deep` 30 dir.
  - `squarify_layout`:
    - Vector vacío o tamaños 0 → `{}`.
    - 3 ítems (60, 30, 10) en `(0,0,1000,600)` → 3 celdas dentro de límites, áreas proporcionales (`area(c0)/area_total ≈ 0.6` ± 0.001, etc.) y solapamiento entre cualquier par de rectángulos igual a 0 (`std::max(0, min(x2) - max(x1)) * std::max(0, min(y2)-max(y1)) < 1.0f` en área).
    - 5000 ítems con `max_cells = 500` → a lo sumo 500 celdas y última etiqueta `"Otros (...)"` con suma total conservada (`sum(cell.size) == sum(items.size)`).
  - `fuzzy_score` / `rank_commands`: prefijo (`"treemap"` en `"Treemap de ocupación"`) puntúa más que subsecuencia suelta; query no relacionada devuelve `-1` y se excluye en `rank_commands`; `max_results` respetado; vacío devuelve hasta `max_results` ordenados por `priority`.
  - `quote_ps_arg` y `build_ps_rclone_command`:
    - `quote_ps_arg("foto de Ana's $test.txt")` == `'foto de Ana''s $test.txt'`.
    - `build_ps_rclone_command("C:\\Program Files\\rclone\\rclone.exe", "D:\\mi conf\\rclone.conf", "copy", "C:\\carpeta origen", "gdrive:destino", true)` → comando que empieza por `& 'C:\Program Files\rclone\rclone.exe' 'copy'`, contiene `'C:\carpeta origen'` y `'gdrive:destino'`, `--config='D:\mi conf\rclone.conf'` (o `'--config=D:\mi conf\rclone.conf'` — elegir formato consistente y fijarlo en test: usar `'--config=' + quote_ps_arg(config_path)`? Si concatenamos `"--config=" + quote_ps_arg(path)` da `--config='D:\mi conf\rclone.conf'`, que en PowerShell también pasa como un único argumento `--config=D:\mi conf\rclone.conf` porque PowerShell concatena adyacentes token sin espacio — sí, `--config='a b'` → 1 argumento. Para máxima claridad sin ambigüedad usar **dos tokens separados por espacio**: `'--config'` y `quote_ps_arg(config_path)` → `... '--config' 'D:\mi conf\rclone.conf'`, inequívoco en PowerShell!). Fijar formato: `& <exe> '<verb>' <src> [<dst>] '--config' '<cfg>' --dry-run` y `--` antes de src? Seguridad extra anti-ruta que empieza por `-`: `valid_path_spec` ya impide rutas que empiezan por `-`, pero añadir `--` separador opcional no hace falta porque `valid_path_spec` garantiza.
- [ ] **Step 2: Implementar en `src/vfs.h` y `src/vfs.cpp` tras ver fallo de link/assert (stubs previos).**
- [ ] **Step 3: Ejecutar `test-all.bat` → `100% tests passed`.**
- [ ] **Step 4: Commit** `feat: add BFS walker, squarified treemap layout, command palette ranking and PowerShell quoting`

---

### Task 3: Estructura de pestañas (`TabCollection` pura) y soporte `hashsum` / comandos en `Rclone`

**Files:**
- Modify: `src/vfs.h`, `src/vfs.cpp` (añadir `TabCollection`)
- Modify: `src/rclone.h`, `src/rclone.cpp` (`file_hash(spec, algo, err)` y `remote_name_of(spec)` si útil)
- Create: `tests/tabs_tests.cpp` (`void run_tabs_tests()`)
- Modify: `tests/logic_tests.cpp`, `tests/test_assert.h`, `CMakeLists.txt`

**Interfaces:**
- En `src/vfs.h` (genérico sobre `std::string` ids para no depender de UI — la colección gestiona metadatos y `controller` guarda el estado completo en un mapa paralelo `tab_id -> TabModel`):
  - `struct TabInfo { std::string id; };`
  - `class TabCollection` (máximo `kMaxTabsPerPane = 8` por lado, 2 lados):
    - `TabCollection()` inicializa cada lado con 1 pestaña de id vacío (el caller los rellena o usa `ensure_seeded(default_fn)`).
    - `size_t add_tab(int side, std::string id)` → añade si `count(side) < 8` (en `add_tab` devuelve el índice nuevo o `size_t(-1)` si ya tiene 8 o `side` inválido; no activa automáticamente o sí activa? Que **active la nueva pestaña** al crearla — esperado por usuario).
    - `bool remove_tab(int side, const std::string &id)` → elimina la pestaña si queda al menos 1; si era activa activa la adyacente más cercana (`min(old_active, size-1)`); devuelve true si la eliminó.
    - `bool select_index(int side, size_t idx)` y `bool select_id(int side, const std::string &id)` (cambian `active_index`).
    - `size_t count(int side) const`, `size_t active_index(int side) const`, `std::string active_id(int side) const`, `std::string id_at(int side, size_t i) const`.
    - `std::vector<std::string> ids(int side) const`, `int index_of_id(int side, const std::string &id) const` (`-1` si no existe).
    - `bool set_tabs(int side, std::vector<std::string> ids, int active_idx)` (restaura estado guardado con límites 1..8 y clamp de active).
- En `Rclone`:
  - `std::string file_hash(const std::string &spec, const std::string &algo, std::string &err) const` — valida `valid_path_spec(spec)`; lanza `run_cli({ "hashsum", algo == "SHA1" || algo == "SHA-1" ? "SHA-1" : "MD5", spec })` (sintaxis real: `rclone hashsum MD5 remote:file` o `--hash MD5`? Verificar con rclone real `rclone.exe hashsum --help` en Task 3 antes de fijar flags — ejecutar en Step 1 `& $rclone hashsum --help` para confirmar argumento posicional). Parsear primera línea de salida: primer token hex de longitud esperada (32 para MD5, 40 para SHA-1); si exit code != 0 o no hex rellena `err` y devuelve `""`. Cachear resultado en memoria por `(algo + "\n" + spec + "\n" + modtime? sin modtime en `hashsum` — cachear en `controller` por `spec` y limpiar al refrescar carpeta, no cachear eternamente en `Rclone`).
  - Tests de `file_hash` con runner inyectado (`set_process_runner_for_tests`) verificando comando y parseo de línea `"d41d8cd98f00b204e9800998ecf8427e  fichero.txt"`, y error cuando exit_code != 0.
- Test `TabCollection`:
  - Inicial por defecto (o tras `set_tabs({"t1"}, 0)`): `count == 1`, `add_tab` hasta 8 devuelve índices y activa la última; la 9ª devuelve `size_t(-1)` y `count` sigue 8.
  - `remove_tab` de activa del medio selecciona índice adyacente correcto; `remove_tab` cuando solo queda 1 devuelve false y no deja `count == 0`; cerrar pestaña no activa mantiene activa la misma `id` aunque cambie su índice.
  - `set_tabs` con 10 ids y `active_idx = 99` recorta a 8 y activa índice válido `< 8`; `set_tabs` con vector vacío crea 1 pestaña (el caller le asigna id nuevo).

- [ ] **Step 1: Consultar sintaxis real de `rclone hashsum --help`** con el `rclone.exe` portable y fijar argumentos exactos antes del test.
- [ ] **Step 2: Escribir `tests/tabs_tests.cpp` y tests de `file_hash` (añadir a `tests/rclone_config_tests.cpp` o archivo nuevo `tests/tabs_hash_tests.cpp`) con stubs → ver fallo.**
- [ ] **Step 3: Implementar `TabCollection` y `Rclone::file_hash`.**
- [ ] **Step 4: Ejecutar `test-all.bat` → 100 % PASS.**
- [ ] **Step 5: Commit** `feat: add pure tab collection and Rclone file_hash helper`

---

### Task 4: Refactor de `Controller` y `Pane` para múltiples pestañas por panel, historial y favoritos (sin romper funciones existentes)

**Files:**
- Modify: `src/controller.cpp` (struct `TabSlot`/`PaneState` ampliado, `cur(side)`, búsqueda por `tab_id`, callbacks nuevos, persistencia en `explorer.json`)
- Modify: `ui/types.slint` (`TabRow { id: string, title: string }`, `FavRow { label: string, detail: string, active: bool }` o reutilizar `string` labels simples — usar structs claros)
- Modify: `ui/backend.slint` (props/callbacks de pestañas, historial forward y favoritos — listadas abajo)
- Create: `ui/tabs.slint` (`export component PaneTabBar` y `export component FavBar`) o añadir en `ui/explorer.slint` directamente (añadir en `ui/explorer.slint` reduce imports y es cohesivo)
- Modify: `ui/explorer.slint` (barra de pestañas arriba del panel, botones atrás/adelante, botón `+` y barra de favoritos sobre paneles en `app.slint`)
- Modify: `ui/app.slint` (props `left-tabs`/`right-tabs` pasadas a `Pane`, barra de favoritos y teclado básico `Ctrl+T`/`Ctrl+W`/`Ctrl+Shift+Tab` opcional)

**Estado en `controller.cpp` (diseño exacto):**
- `PaneState` añade: `std::string id = new_id();`, `std::string filter_text;`, `std::map<std::string, int64_t> dir_sizes;`, `bool searching = false;` (modo resultados recursivos), `std::string search_root_label;`, `NavHistory hist;` (mantiene `back` antiguo o migra `back` al struct `NavHistory hist` — **sustituir `p.back` por `hist.back`** en `navigate` y `on_pane_back` para usar `go_back`/`go_forward` puros y testeados).
- Estructura por lado:
  ```cpp
  struct PaneSet {
      std::vector<std::shared_ptr<PaneState>> tabs;
      size_t active = 0;
  };
  std::vector<std::shared_ptr<PaneState>> pane_sets_[2]; // o PaneSet tabs_[2];
  PaneState &cur(int side) { auto &ts = pane_sets_[side]; if (ts.empty()) { auto p = std::make_shared<PaneState>(); ts.push_back(p); } if (active >= ts.size()) active = 0; return *pane_sets_[side][active]; }
  std::shared_ptr<PaneState> find_tab(int side, const std::string &tab_id) const; // nullptr si cerrada
  ```
  - Sustituir todas las apariciones de `pane_[side]`/`pane_[0]`/`pane_[1]` por `cur(side)`/`cur(0)`/`cur(1)` mediante script cuidadoso (`pane_\[(side|0|1)\]` → `cur($1)`), eliminando `PaneState pane_[2];`. `apply_remotes` (líneas 810-822) recorre todas las pestañas de ambos lados para verificar si su `remote` existe; si un remoto ya no existe solo en esa pestaña resetea esa pestaña y refresca header/modelo de la activa.
- Propiedades sincronizadas para mostrar la pestaña activa (`sync_active_tab_to_backend()` llamada tras seleccionar pestaña, navegar, ordenar, filtrar):
  - `left_remote_index`, `left_path`, `left_loading`, `left_error`, `left_summary`, `left_sort_key`, `left_sort_asc`, `left_filter_text`, y `B().set_left_files(cur(0).model)` (cambiar el modelo `VectorModel` al puntero `model` de la pestaña activa mediante `B().set_left_files(p.model)` — Slint soporta cambiar el modelo enlazado llamando a `set_left_files(shared_ptr<VectorModel<FileRow>>)` exactamente como se hace en `start()` con `b.set_left_files(pane_[0].model)`!). Lo mismo para lado derecho.
  - Modelos de pestañas `left-tabs`/`right-tabs` de tipo `[string]` con los títulos (`short_tab_title(p.remote, p.path)` — actualizar título al navegar en esa pestaña) y propiedades `left-active-tab`/`right-active-tab` (índice activo). Mantener simple `[string]` + índice activo para no requerir struct extra en `types.slint`; para favoritos usar `[string]` de etiquetas + `callback fav-open(int)` y `callback fav-remove(int)` (índice estable basado en `favorites_` vector, sin orden aleatorio — barra solo muestra favoritos en su orden guardado; sin riesgo de índice cruzado). **Decisión simplificadora (ruling):** pestañas como `[string]` títulos + índice activo y favoritos como `[string]` etiquetas + callbacks por índice sobre `std::vector<FavoriteItem> favorites_` (vector que no cambia mientras se clica la barra; los callbacks de clic vienen del mismo modelo que renderiza).
- Callbacks nuevos en `Backend`:
  - `callback tab-select(int side, int index);`
  - `callback tab-new(int side);`
  - `callback tab-close(int side, int index);` (índice de pestaña a cerrar — soporta cerrar pestaña de fondo con su `×` sin activarla primero; cerrar activa selecciona vecina y sincroniza `left-*` desde ella).
  - `callback pane-forward(int side);`
  - `callback pane-hard-refresh(int side);` (ignora caché — Ctrl+F5 y botón con Ctrl)
  - `callback pane-favorite-toggle();` (añade o quita favorito de la carpeta actual en el panel activo y guarda `explorer.json`).
  - `callback fav-open(int index);` (navega el panel activo `active-side` a ese favorito: `navigate(active_side, fav.remote, fav.path)`).
  - `callback fav-remove(int index);` (borra favorito y persiste).
  - Props: `in property <[string]> left-tabs, right-tabs, favorites;`, `in property <int> left-active-tab: 0, right-active-tab: 0;`, `in-out property <string> left-filter-text, right-filter-text;`, `in-out property <bool> left-fav-active, right-fav-active: false;`.
- Carga al arrancar (`start()`):
  - Inicializar pestañas por defecto como hoy (`izq`: local `user_profile`, `der`: local `""` — igual comportamiento 1.7). Luego llamar `load_explorer_state(saved)` → si existe y carga OK, aplicar sus pestañas (validando `p.path` local/remote y creando `PaneState` por pestaña con `id = new_id()`, `navigate` inicial o `load` de cada pestaña? Cargar de inmediato solo las 2 pestañas activas (`load(0)` y `load(1)`) y dejar las pestañas de fondo marcadas `needs_load = true` para cargarse perezosamente la primera vez que se seleccionan — ahorra abrir 16 listados remotos al arrancar! Añadir campo `bool loaded_once = false` en `PaneState` para carga perezosa).
  - Cargar favoritos `favorites_` y construir modelo `favorites` de `label` (`Fav.label`).
- Persistencia de pestañas/favoritos: llamar `save_explorer_tabs()` (construye `ExplorerSavedState` con `(p.remote, p.path)` de cada pestaña, `active` y `favorites_`) tras `tab-new`, `tab-close`, `tab-select`, `navigate` (guardar posición de cada pestaña al navegar — guardar en cada navegación es barato y evita perder estado al cerrar) y cambios de favoritos.
- UI `Pane` en `ui/explorer.slint`:
  - Nuevas props: `in property <[string]> tabs; in property <int> active-tab: 0;`, manteniendo el resto de props existentes.
  - Barra de pestañas de `height: 34px` al inicio del `VerticalLayout` antes de la barra de origen/ruta (`background: Theme.surface2` con chips: `for t[i] in root.tabs` → Rectangle chip con `background: i == root.active-tab ? Theme.surface : transparent`, Text `t` elided max width ~130px, botón `×` pequeño visible si `root.tabs.length > 1`, `TouchArea` que llama `Backend.tab-select(root.side, i)` y `IconBtn`/Text `×` que llama `Backend.tab-close(root.side, i)` — cuidado con dos `TouchArea` superpuestos: poner `TouchArea` de selección de fondo del chip detrás y botón `×` por encima con su propio `TouchArea` o componente propio donde el `TouchArea` exterior excluya área de `×`? En Slint el último hijo se pinta encima y recibe el evento — un `IconBtn` de cierre declarado **después** del `TouchArea` de selección dentro del chip recibe su clic sin disparar selección. Patrón usado en `app.slint` `NavItem`).
  - Botón `+` al final de la barra de pestañas → `Backend.tab-new(root.side)` (deshabilitado visualmente si `root.tabs.length >= 8`).
  - Botón adelante `IconBtn` con glyph `\u{E72A}` junto al de atrás `\u{E72B}` → `Backend.pane-forward(root.side)`.
  - Barra de favoritos en `app.slint` justo encima de `// Panes` (solo visible si `Backend.favorites.length > 0`, altura 34px): `HorizontalLayout` con `Text { text: "★ Favoritos:"; ... }` y `ListView` horizontal? Slint `ListView` tiene orientación? En Slint `ListView` por defecto es vertical — usar `HorizontalLayout` con `for f[i] in Backend.favorites` hasta ~8 favoritos (`favorites` razonables 3–10; cap visual de los primeros 8 con `if i < 8`) de componentes chip con `TouchArea` para `fav-open(i)` y botón pequeño `×` para `fav-remove(i)`. Añadir además botón estrella en toolbar (`ToolBtn` o `IconBtn`) en barra de acciones del explorador (`ExplorerPage`): `ToolBtn { glyph: "\u{E734}"; text: "Favorito"; clicked => { Backend.pane-favorite-toggle(); } }` (ajustar anchos de `ToolBtn` para que quepa en 1000px min-width — ya hay 11 ToolBtns y `min-width: 1000px` con `padding` podría desbordar a la derecha. En vez de `ToolBtn` extra grande, poner botón estrella `IconBtn` en la **barra de ruta de cada `Pane`** junto al botón refrescar — cabe en 30px y no añade ancho horizontal a la barra principal!).

- [ ] **Step 1: Añadir `types` si hace falta (no, usamos strings), `Backend` props/callbacks, `explorer.slint` y `app.slint` (tab bar, botón adelante, estrella favoritos y barra de favoritos).**
- [ ] **Step 2: Refactor `controller.cpp` (`PaneSet`, `cur`, `find_tab`, reemplazo `pane_[...]` → `cur(...)` con script y revisión manual de cada referencia al puntero/índice de pestaña en callbacks asíncronos).**
  - En `load(side)`: capturar `tab_id = cur(side).id` y `gen = ++cur(side).gen`; en `post` usar `auto tp = find_tab(side, tab_id); if (!tp || tp->gen != gen) return;` y solo si `tp` es la pestaña activa del lado actualizar `B().set_left_loading`/`left_error`/modelos visibles (método `sync_tab_to_backend(side, tp)` que solo escribe en `Backend` si `tp == &cur(side)`).
- [ ] **Step 3: Compilar tests + app completa (`app-build.bat`) → 0 errores.**
- [ ] **Step 4: Ejecutar `ctest` completo + smoke test manual automatizado en `APPDATA` temporal** (abrir app 10s, cerrar limpio, verificar que se crea `explorer.json` tras interacción o en cierre — guardar `explorer.json` también en `shutdown()` para persistir pestañas/favoritos siempre al cerrar).
- [ ] **Step 5: Commit** `feat: add up to 8 persistent tabs per pane, forward history and favorites`

---

### Task 5: Caché TTL con stale-while-revalidate, columna Tipo, tamaños de carpetas y filtro en carpeta

**Files:**
- Modify: `src/controller.cpp` (`DirCache cache_`, integración en `load(side, force, silent)`, invalidación tras mutaciones, `all_entries` vs `entries`, tamaños BFS por tab_id)
- Modify: `ui/types.slint` (`FileRow` añade `type: string` al final)
- Modify: `ui/explorer.slint` (columna Tipo, campo filtro en cabecera o fila compacta, botón calcular tamaños y cancelar)
- Modify: `ui/backend.slint` (props/callbacks de filtro, tamaños y búsqueda — búsqueda recursiva completa en Task 6 para compartir BFS, o implementar ambas aquí si natural; separar: aquí filtro + tamaños, Task 6 búsqueda recursiva y menú contextual)

**Interfaces `Backend` nuevas:**
- `in-out property <string> left-filter-text, right-filter-text;`
- `callback pane-filter-changed(int side, string text);`
- `callback pane-calc-sizes(int side);`
- `callback pane-cancel-sizes(int side);`
- `in property <bool> left-sizes-busy, right-sizes-busy: false;`

**Reglas en `controller.cpp`:**
- `PaneState` añade: `std::vector<Entry> all_entries;` (la lista completa sin filtrar), `bool sizes_busy = false; std::shared_ptr<std::atomic<bool>> sizes_cancel;` (`sizes_cancel` compartido con worker para cancelar sin data race).
- `load(int side, bool force = false, bool quiet = false)` (el método existente `void load(int side)` cambia firma a `void load(int side, bool force = false, bool quiet = false)` con defaults → llamadas existentes `load(side)` compilan sin cambios):
  - Aplica en `PaneState &p = cur(side)`:
    - `tab_id = p.id`, `gen = ++p.gen`.
    - Si `drives_view()` local o `!rc_.available()`: igual que ahora (además `p.all_entries` actualizado).
    - `spec = p.spec()`, `type = remote_type_for(p.remote)` (buscar en `remotes_` nombre `p.remote` → `r.type`, si `p.remote.empty()` → `""`), `ttl = default_dir_ttl_ms(type)`.
    - Si `!force`: `auto lk = cache_.lookup(spec, now_unix_ms(), ttl);` (`now_unix_ms()` ya existe en `store.h`):
      - Si `lk.state == CacheState::fresh`: `p.all_entries = lk.entries; p.loading = false; p.error.clear(); apply_pane_filter_and_model(side, p);` y solo sincronizar UI `left-*` si es pestaña activa; **return sin lanzar proceso**.
      - Si `lk.state == CacheState::stale`: poblar `p.all_entries = lk.entries; p.loading = false;` mostrar datos ya (sin overlay spinner bloqueante si `quiet` o stale → pasamos `revalidate_silent = true` para no poner `loading = true` mientras refresca en segundo plano) y **continuar** al `spawn` para refrescar en segundo plano.
    - En `spawn`: `auto r = rc_.list(spec, &err);` y en `post`:
      - `auto tp = find_tab(side, tab_id); if (!tp || tp->gen != gen) return;` (descartado si pestaña cerrada o nueva navegación).
      - Si `r`: `cache_.put(spec, *r, now_unix_ms());`
      - `tp->all_entries = r ? *r : vector<Entry>{}; tp->dir_sizes.clear()`? Conservar tamaños ya calculados para carpetas que sigan existiendo: reconstruir `new_sizes` solo para nombres de carpetas presentes en nuevas `all_entries`. `tp->loading = false; tp->error = r ? "" : err;`
      - Si `tp` es la pestaña activa del lado (`find_tab(side, cur(side).id) == tp`): llamar `apply_pane_filter_and_model(side)` que rellena `tp->entries` filtrando `tp->all_entries` por `tp->filter_text` (y si `tp->searching` salta filtro simple o filtra sobre resultados), intersecta `tp->selected`, ordena `sort_entries`, `rebuild_model` y actualiza `B().set_left_loading/error` — **nunca** escribir en `Backend` para pestaña no activa (su `tp->model` interno puede actualizarse para cuando se vuelva a ella, pero `Backend` solo se toca para la activa).
- `rebuild_model(int side)` usa `p.entries` (ya filtrados); `r.size = e.is_dir ? (p.dir_sizes.count(e.name) ? S(format_size(p.dir_sizes[e.name])) : S("—")) : S(format_size(e.size));` — o mantener `""` si no calculado y `"Calculando…"` para dirs cuyo nombre está en `p.size_loading_names`? Usar `"—"` para carpeta sin tamaño calculado y tamaño formateado cuando esté calculado, limpio y claro. `r.type = S(entry_type_label(e.name, e.is_dir));` — añadir `HeaderCell` `"Tipo"` de ancho 75px antes de Modificado/Tamaño y `Text` correspondiente en cada fila de `explorer.slint` (ajustar `width` de Modificado de 150px a 130px para que quepa Tipo sin apretar Nombre en min-width 1000px).
- Orden por Tipo: `pane_sort` con key `"type"` en `sort_entries` (comparar `entry_type_label` alfabéticamente y fallback por nombre, manteniendo carpetas primero).
- Filtro: `pane-filter-changed(side, text)` actualiza `p.filter_text` y llama `apply_pane_filter_and_model` que ejecuta `filter_visible_entries(p.all_entries, p.filter_text, p.selected)` → `p.entries`, `sort_entries(p)`, `rebuild_model(side)` y actualiza `left_filter_text`/`right_filter_text` (sincronizado en `sync_active_tab_to_backend`). Al cambiar de pestaña activa `left-filter-text` toma el valor de esa pestaña (independiente por pestaña). Añadir campo `TextField` compacto en la cabecera de columnas o en barra de ruta? En barra de ruta ya hay 6 controles; poner fila fina de 32px bajo `Sep` tras cabecera de columnas o integrar `TextField` de filtro en la barra de cabecera derecha? Mejor fila compacta encima de cabecera de columnas a la derecha? Colocar un `TextField` dentro de la barra de ruta reduciría ancho del path; crear **barra de búsqueda/filtro de 34px justo debajo de la cabecera de columnas** con `TextField { placeholder: root.searching ? "Buscar en toda la carpeta…" : "Filtrar esta lista por nombre…" ... }`? Para no mezclar Task 6, aquí ponemos filtro instantáneo y Task 6 añade junto a él botón `"Buscar recursivamente"` y modo resultados (misma fila diseñada ya pensando en Task 6: `TextField` + botón lupa `Buscar` recursivo + botón cerrar resultados en Task 6).
- Tamaños bajo demanda:
  - Botón en barra lateral del panel (junto a estrella) o en barra de acciones? IconBtn en barra de ruta con tooltip/texto alternativo no hay tooltip en IconBtn (`IconBtn` props: glyph, box, tint — sin tooltip). Usar botón compacto en la barra de filtro debajo de columnas: `Btn { compact: true; text: root.sizes-busy ? "Cancelar tamaños" : "Calcular tamaños"; ... }` — sitio natural junto al filtro y con etiqueta legible (sin depender de adivinar iconos).
  - Al pulsar: si `sizes_busy` cancela (`sizes_cancel->store(true)`). Si no, lanza en `spawn` `bfs_walk_files(p.spec(), list_fn usando rc_.list, keep_name = [](const string&){return true;}, 200000, cancel_flag, on_progress posting summary/progress a la pestaña si activa)` y al terminar en `post` (buscando por `tab_id` y gen de tamaños `size_gen` independiente para no cancelar por cambio de filtro) actualiza `tp->dir_sizes = wr.top_dir_bytes`, pone `sizes_busy = false` y llama `rebuild_model` + `update_summary` solo si activa; si `wr.cancelled` conserva resultados parciales marcando `"tamaños parciales"` en summary temporal o simplemente no los aplica si cancelado a mitad (`top_dir_bytes` parcial útil — aplicar los que hay y avisar en toast si cancelado? Aplicar parciales y toast `"Tamaños calculados (escaneo detenido antes de terminar)."` solo si ese panel sigue activo).
  - Cancelar `sizes` también al navegar en esa pestaña (`navigate` pone `sizes_cancel->store(true)` y `sizes_busy = false` — pero el worker seguirá y al hacer `post` comprobará `size_gen` para no sobreescribir carpeta nueva con tamaños de carpeta vieja: incrementar `p.size_gen` en `navigate` y capturar `size_gen` en el lanzamiento).

- [ ] **Step 1: Actualizar `ui/types.slint`, `ui/backend.slint`, `ui/explorer.slint` (columna Tipo, barra filtro + botón calcular tamaños).**
- [ ] **Step 2: Implementar lógica en `controller.cpp` (caché, invalidaciones, filtro con selección segura, `bfs_walk_files` para tamaños).**
  - Invalidar caché en `refresh_pane` solo si `force`: distinguir `refresh_pane(side)` normal (usa TTL con stale-while-revalidate) y `invalidate_pane_and_children(side)` (tras crear/renombrar/borrar o terminar transferencias en `run_job`/`start_task` `on_done` existentes y `compare_copy`/`compare_delete` — buscar dónde se refrescan paneles tras mutaciones `refresh_pane(0); refresh_pane(1);` y añadir antes `cache_.invalidate_prefix` de `spec` para esos dos paneles y/o usar `load(side, true)` en mutaciones locales). Simplificar seguro: en las rutas de mutación ya existentes que refrescan ambos paneles llamar `cache_.clear()` (invalidación total tras operación que modifica nube/disco — simple, cero riesgo de ver datos rancios tras tus propias mutaciones, y la caché vuelve a llenarse en los siguientes `load`) y en navegación normal entre pestañas usar TTL/stale. `Ctrl+F5` llama `load(side, true)` forzando fetch aunque haya `fresh` (y al llegar hace `cache_.put`).
- [ ] **Step 3: Compilar app + tests y ejecutar `ctest` → 100 % PASS. Smoke test de apertura limpio.**
- [ ] **Step 4: Commit** `feat: add directory cache, type column, folder size calculation and instant filtering`

---

### Task 6: Búsqueda recursiva en la carpeta actual y menú contextual con Copiar comando rclone, Propiedades y hash

**Files:**
- Modify: `src/controller.cpp` (modo búsqueda recursiva por tab, cancelar/volver, acciones de menú contextual, propiedades y hash usando `rc_.file_hash`)
- Modify: `ui/backend.slint` (props/callbacks búsqueda y menú contextual + propiedades)
- Modify: `ui/explorer.slint` (botón Buscar recursivo, barra de modo búsqueda y detección clic derecho en fila)
- Create: `ui/explorer_extras.slint` (`ContextMenuOverlay`, `PropertiesDialog`) exportando ambos componentes; importar en `ui/app.slint` y renderizar al final de `AppWindow` sobre los demás overlays.

**Interfaces `Backend`:**
- Búsqueda recursiva:
  - `in property <bool> left-searching, right-searching: false;` `in property <string> left-search-banner, right-search-banner;`
  - `callback pane-recursive-search(int side, string query);` (usa el texto del campo de filtro/búsqueda actual de ese panel: `pane-filter-changed` guarda `p.filter_text` y el botón `"Buscar recursivo"` llama con ese texto; también al pulsar Enter en el campo de filtro — `TextField.accepted` en Slint llama `Backend.pane-recursive-search(side, t)` para que teclear y dar Enter busque en toda la carpeta — muy natural).
  - `callback pane-exit-search(int side);`
  - `callback pane-cancel-search(int side);` (mientras `p.search_busy` botón cambia a `"Cancelar"`).
- Menú contextual:
  - Props: `in property <bool> context-open: false;`, `in property <string> context-title: "", context-subtitle: "";`
  - callbacks: `pane-context-open(int side, int row, float x, float y)` (en `controller.cpp` selecciona esa fila si no estaba seleccionada — regla estándar: si `p.selected.count(e.name)` no está ya, limpiar `selected` y poner solo ese nombre, como hace el Explorador de Windows con selección simple; guardar `context_side_` en `Controller` — lo usan todos los callbacks del menú para operar sobre el panel correcto aunque `active-side` cambie después, y `active-side = context_side_` para que los atajos/acciones existentes de `controller` que usan `active-side` operen sobre el lado correcto; revisar qué funciones existentes usan `active-side` en `Backend`: `rename_selected`, `delete_selected`, `copy_link` leen `B().get_active_side()` probablemente — fijar `B().set_active_side(side)` en `context-open` garantiza coherencia total).
  - `callback context-close();`
  - Acciones de menú (callbacks `context-action(string action)` único con IDs estables — evita 12 callbacks sueltos): IDs `"open"`, `"copy_right"`, `"copy_left"`, `"move_right"`, `"move_left"`, `"rename"`, `"delete"`, `"link"`, `"props"`, `"hash_md5"`, `"hash_sha1"`, `"size"`, `"cmd_copy"` (comando copiar al otro panel), `"cmd_dry"` (simulación copiar al otro panel o `lsjson` si no hay destino).
  - Menú `ui/explorer_extras.slint` componente `ContextMenuOverlay`: Rectangle a pantalla completa transparente con `TouchArea` que al clic fuera llama `context-close()`, y tarjeta `Rectangle` posicionada en `(min(Backend.context-x, root.width - menu.width - 12px), min(Backend.context-y, root.height - menu.height - 12px))` — añadir props `context-x`, `context-y` al backend (float) y en `explorer.slint` pasar `root.absolute-position.x`/`y` + posición de fila? En `TouchArea` `pointer-event` `e.position` no siempre es relativo a toplevel; en Slint `root.absolute-position` da la posición de un elemento en la ventana (`absolute-position` existe en Slint como propiedad built-in de todos los elementos — comprobar compilando; si no, posición calculada `root.x` o menú anclado fijo al borde inferior del panel — usar `absolute-position` y verificar compilación Slint). Cada ítem es `Rectangle` altura 32px con `Text` y `TouchArea` que llama `Backend.context-action("...")` (el controlador primero cierra el menú `context-open=false` y luego ejecuta la acción en `post` inmediato de UI para que un modal de propiedades o confirmación no quede detrás del overlay).
- Propiedades modal:
  - Props: `in property <bool> props-open: false;`, `in property <string> props-name, props-path, props-type, props-size, props-date, props-hash: ""`, `in property <bool> props-hash-busy: false;`
  - callbacks: `props-close()`, `props-copy-path()`, `props-copy-hash()`.
  - Diálogo `PropertiesDialog` basado en `Modal` (`ui/explorer_extras.slint` puede definir su propio `Modal` o importar/exportar `Modal` — `Modal` en `dialogs.slint` no tiene `export` (es `component Modal`), así que en `explorer_extras.slint` definimos un layout propio con `Theme.scrim` o exportamos `Modal` desde `dialogs.slint`? Añadir `export` a `component Modal` en `dialogs.slint` es un cambio de 1 palabra y permite reutilizar el `Modal` exacto de la app en `palette.slint`, `treemap.slint` y `explorer_extras.slint` — ¡hacer eso! `export component Modal` en `dialogs.slint`).
  - Al abrir Propiedades desde menú (o `Ctrl+K`): rellenar campos de la primera entrada seleccionada (`selected_entries(side)`): nombre, ruta completa `entry_join(p, e.name)`, tipo `entry_type_label`, tamaño (o tamaño calculado para dir si en `dir_sizes`), fecha `format_date(e.modtime)`, hash vacío con botones `"Calcular MD5"`, `"Calcular SHA-1"`. Los botones de hash llaman `props-hash-cmd(string algo)` (añadir callback `props-hash(string algo)`): lanza en `spawn` `rc_.file_hash(spec, algo, err)` → `post` actualiza `props-hash` con hex o mensaje de error corto y `props-hash-busy = false` (si `props-open` sigue true y `spec` no cambió desde apertura — capturar `props_gen_` int incrementado cada vez que se abre/cambia propiedades para no escribir hash viejo en otra selección).

- Búsqueda recursiva comportamiento:
  - `pane-recursive-search(side, query)` (también Enter en campo filtro): `q = trim(query)`; si `q.empty()` → `toast("Escribe texto para buscar en la carpeta y subcarpetas.", true)`; no lanzar si `p.drives_view()` o `p.spec().empty()` sin remote (evitar escanear toda una raíz sin querer? Permitir solo si `!p.drives_view()`; para local raíz de carpeta sí).
  - Cancela búsqueda previa en ese panel (`p.search_cancel->store(true)`), crea nuevo `std::shared_ptr<std::atomic<bool>> sc = make_shared...` y `sg = ++p.search_gen`; `p.search_busy = true; p.loading = true` (muestra spinner + progreso en banner).
  - `spawn` llama `bfs_walk_files(p.spec(), list_fn, keep_name = [&](const string &n){ return name_matches_text(n, q); }, 100000, sc.get(), on_progress)` — `on_progress` con *throttle* (post como máximo cada 500 ms usando último `t_post` local en el worker) actualiza `tp->` banner de progreso en Backend solo si la pestaña sigue activa (`"Buscando… N carpetas revisadas, M archivos encontrados"`).
  - `post` final: buscar pestaña por `tab_id`; si no existe o `tp->search_gen != sg` descartar (mismo cuidado que caché). Poner `p.all_entries = wr.files; p.searching = true; p.search_busy = false; p.loading = false; p.selected.clear(); p.anchor = -1; p.filter_text = "";` (**limpiar `filter_text` al entrar en resultados de búsqueda** para no volver a filtrar dos veces con distinta cadena y mostrar `left-filter-text = ""` — los resultados ya están filtrados por `keep_name` en el walker). `apply_pane_filter_and_model` mostrará `all_entries` completo. Banner en UI: si `p.searching` mostrar barra informativa encima de la lista (`"Resultados en " + spec + " (" + N + " archivos)"` + botones `"Volver a carpeta"` (`pane-exit-search`) y `"Cancelar"` si `search_busy`). `pane-exit-search` limpia `p.searching = false`, pone `all_entries` desde caché (o fuerza `load(side, true)` fresco para asegurar ver cambios tras borrados en resultados) — simplemente `cache_.invalidate(spec)` + `load(side, false)` y `p.searching = false` inmediato.
  - Navegar en el panel (`navigate`) sale de modo búsqueda (`p.searching = false; p.search_cancel->store(true)`).
  - Al salir de búsqueda o refrescar tras mutaciones en modo búsqueda: invalidar caché y hacer nueva búsqueda o volver a carpeta (`refresh_pane(side)` si `p.searching` ejecuta `pane-recursive-search` de nuevo con la última consulta guardada en `p.last_search_query` — guardar `p.last_search_query` para que F5 actualice resultados en lugar de mezclarlos con `load` normal; implementar en `load`: `if (p.searching) { lanzar búsqueda de nuevo o refrescar; }` — más simple: en `on_pane_refresh` si `p.searching` llamar `start_recursive_search(side, p.last_search_query)` y en `load(side)` si `p.searching` volver a lanzar búsqueda en vez de `list` normal. Asegurar que después de borrar/copiar desde resultados la lista se actualiza — en callbacks post-operación existentes que llaman `refresh_pane(side)` `refresh_pane` llama `load` que con `p.searching` relanza búsqueda con `last_search_query`. Coherente y sin resultados fantasma).

- Copiar comando rclone (`context-action` `"cmd_copy"` / `"cmd_dry"` y también botón menú adicional en paleta):
  - Origen: si hay selección de 1 elemento → `entry_join(p, e.name)`; si varios → `p.spec()` (carpeta contenedora, indicarlo en toast/nota) o mejor siempre carpeta actual para comando de carpeta y para selección única la ruta completa: tomar primera selección `selected[0]` `spec_item = entry_join(p, selected[0].name)`.
  - Destino: carpeta actual del **otro panel** (`other_pane.spec()`), comprobar `other_pane` no es `drives_view` (si `other_pane` no tiene carpeta concreta mostrar toast pidiendo abrir carpeta destino en el otro panel para el comando de copia, pero `"cmd_ls"` — comando de listado `rclone lsjson '<spec>'` — siempre disponible; incluir en menú también `"cmd_ls"` `"Copiar comando de listar aquí"`).
  - Construir comando PowerShell con `build_ps_rclone_command(rc_.executable(), store_.settings.rclone_config_path, verb, src, dst, dry_run)` (`verb = "copy"`, `dry_run = true` para simulación). Copiar con `plat::set_clipboard(cmd)` y `toast("Comando copiado. Pégalo en PowerShell.")` (el comando contiene rutas entre comillas simples, sin secretos porque `rclone.conf` gestiona credenciales — solo ruta al `.conf` si alternativo).

- [ ] **Step 1: Añadir `export` a `Modal` en `dialogs.slint`, callbacks/props en `backend.slint`, menú y diálogo en `ui/explorer_extras.slint`, y montar en `app.slint` + botones de búsqueda/clic derecho en `explorer.slint`.**
- [ ] **Step 2: Implementar en `controller.cpp` (búsqueda recursiva por tab_id y search_gen, menú contextual seguro con `context_side_`, propiedades y hashes con `props_gen_`).**
  - Clic derecho en fila de `explorer.slint` dentro del `TouchArea` existente: en `pointer-event(e)` si `e.kind == PointerEventKind.down` y `e.button == PointerEventButton.right` llamar `Backend.pane-context-open(root.side, i, ...)` y poner `e.button` no interfiere con left (`left` ya maneja selección). Posición `x, y`: usar coordenadas calculadas como `root.absolute-position.x + self.absolute-position.x`? En Slint `absolute-position` de un `Rectangle` ya es global a la ventana — usar `row-rect.absolute-position.x` (o directamente posición fija dentro del panel `x = root.width * 0.4`, `y = row_y` para evitar riesgo de propiedad inexistente: probar `absolute-position` compilando; si Slint 1.19 no expone `absolute-position` en Slint DSL usar posición dentro del panel con variables locales). Alternativa sin depender de `absolute-position`: renderizar el menú contextual **dentro de `Pane`** (como overlay `z` local sobre la lista de ese panel) en vez de en `AppWindow` — entonces sus coordenadas son simplemente `parent.width`/`parent.height` y posición `x` de fila `0` o `160px`, `y = min(root.height - menu.height, 100px + i * 30px)` (posición relativa al panel inmediatamente junto a la fila clicada, sin propiedades globales, y el clic fuera en cualquier parte de la app se cierra con un `FocusScope`/`TouchArea` a pantalla del panel). **Mejor solución simple:** dibujar el menú contextual dentro de `Pane` al final del `VerticalLayout` como elemento flotante (`z` por ser último en declaración en `Pane` root `Rectangle` — en Slint hijos posteriores se dibujan encima; añadir `if root.context-open: Rectangle` al final del cuerpo raíz de `Pane` con `width: parent.width; height: parent.height;` y `TouchArea` de fondo transparente para cerrar y tarjeta de menú posicionada en coordenadas del panel) — sin overlays globales ni coordenadas absolutas entre componentes. Pasar props `context-open`, `context-x`, `context-y` y callbacks `context-action`, `context-close` a `Pane`. **Adoptado:** el context menu vive dentro de `Pane`, `PropertiesDialog` como modal global en `app.slint`.
- [ ] **Step 3: Compilar app + tests, `ctest` 100 % PASS y smoke test de la app real (abrir, invocar `context` vía UI? Smoke de arranque sin errores).**
- [ ] **Step 4: Commit** `feat: add recursive folder search, context menu, properties and hash calculation`

---

### Task 7: Paleta de comandos `Ctrl+K`

**Files:**
- Create: `ui/palette.slint` (`export component PaletteDialog`)
- Modify: `ui/types.slint` (`CommandRow { id: string, title: string, hint: string }`)
- Modify: `ui/backend.slint` (props/callbacks paleta)
- Modify: `ui/app.slint` (importar y mostrar `PaletteDialog`, atajos `Ctrl+K`, Escape para cerrar overlays)
- Modify: `src/controller.cpp` (construcción del catálogo dinámico `CommandItem` de C++ → `CommandRow` filtrado por `rank_commands` y dispatcher de `id` de comando)

**Interfaces `Backend`:**
- `in property <bool> palette-open: false;`
- `in property <[CommandRow]> palette-items;`
- `in-out property <string> palette-query: "";`
- callbacks: `palette-show()`, `palette-close()`, `palette-query-changed(string)`, `palette-run-id(string id)` (recibe `id` exacto del item clicado/Enter — cero problemas de índice filtrado).

**Catálogo de comandos en `controller.cpp` (`std::vector<CommandItem> all_palette_commands() const` — UI solo en hilo UI):**
- Navegación: `"page.explorer"`, `"page.remotes"`, `"page.jobs"`, `"page.mounts"`, `"page.history"`, `"page.settings"` (título español claro, hint `"Ir a la sección..."`).
- Remotos actuales (`remotes_`): `"open-left.remote:<name>"` y `"open-right.remote:<name>"` → navega panel correspondiente a ese remoto (`navigate(side, name, "")` abre la raíz del remoto). Título `"Abrir <name> en panel izquierdo"` / `"...derecho"`.
- Jobs (`store_.jobs`): `"job-run.<id>"` (`"Ejecutar trabajo: <name>"` — si `needs_preview(j->options)` llama `preview_sync_then_confirm(id)` respetando seguridad obligatoria de sync; si no `run_job(id, false, "manual")`) y `"job-sim.<id>"` (`"Simular trabajo: <name>"` → `run_job(id, true, "preview")` con diálogo de plan existente — cuidado: para `preview` `run_job` ya hace dry_run y muestra plan en `finish_task` si `t->dry && ok` → `show_plan` se abre. Comprobar que `t->plan` se crea para dry runs — buscar en `start_task` si `t->dry` crea `t->plan = make_shared<PlanCollector>()`; revisar líneas ~1320 de `controller.cpp` para confirmar).
- Favoritos: `"fav.goto.<index>"` (`"Ir a favorito: <label>"` → navega panel activo).
- Acciones de panel/explorador (operan sobre `Backend.active-side`):
  - `"act.tab_new"` → nueva pestaña panel activo; `"act.tab_close"` → cerrar pestaña activa panel activo (si >1).
  - `"act.focus_filter"` → enfoque filtro? Mejor acciones concretas: `"act.calc_sizes"` (calcular tamaños de carpetas panel activo), `"act.treemap_left"`, `"act.treemap_right"` (abrir Treemap de panel izq/der), `"act.fav_toggle"` (marcar/quitar favorito), `"act.refresh"` (actualizar carpeta ignorando caché = `load(active_side, true)`).
  - Operaciones existentes (reutilizan métodos ya seguros con confirmación): `"act.copy_right"` (`transfer_selected(true, false)` — solo si `active-side == 0`? `copy-selected` en app.slint llama `Backend.copy-selected(Backend.active-side == 0)` → reproducir exacto `transfer_selected(active_side == 0, false)`? Ojo: `copy-selected(true)` en código significa copiar **a la derecha** (`int from = to_right ? 0 : 1`) — en `app.slint` existente pasa `Backend.active-side == 0` a `copy-selected` lo que para panel izq activo pasa `true` (copiar a derecha) y panel der activo pasa `false` (copiar a izquierda). Reutilizar `transfer_selected(cur_active == 0, false)` exactamente igual para coherencia), `"act.move_right"`, `"act.rename"`, `"act.new_folder"`, `"act.delete"`, `"act.compare"` (`start_compare()`), `"act.sync"` (`open_job_form(nullptr, true)`), `"act.queue_pause"` (toggle cola).
  - `"cmd.copy_folder"` / `"cmd.list_folder"`: copiar comando PowerShell `copy`/`lsjson` de la carpeta del panel activo al portapapeles.
- `rank_commands(all, query, 30)` de `vfs.cpp` selecciona y ordena; mapear a `std::vector<CommandRow>` y `B().set_palette_items(make_shared<VectorModel<CommandRow>>(...))` (o `VectorModel` persistente `palette_model_` como los demás — usar miembro `palette_model_` inicializado en `start()` con `b.set_palette_items(palette_model_)` siguiendo patrón del código).
- `palette-query-changed(text)` guarda `palette_query_` y refresca modelo; al abrir (`palette-show`) resetea `palette-query = ""` y lista inicial priorizada (pages + jobs + acciones frecuentes con `priority` alto).
- UI `PaletteDialog`:
  - En vez de `Modal` centrado estándar, overlay propio con `background: Theme.scrim`, `TouchArea` para cerrar, y tarjeta situada arriba-centro (`width: min(640px, parent.width - 60px); x: (parent.width - self.width)/2; y: 80px; height: min(520px, parent.height - 120px);`) con `FocusScope` local:
    - `init => { ti_focus.focus(); }` — hacer focus en el `TextField`: `TextField` tiene `out property <bool> has-focus` pero no expone `focus()` público (su `ti` interno no es accesible fuera). Para garantizar foco de teclado al abrir en Slint: envolver el `TextField` en un `FocusScope` o usar propiedad local y añadir `public function focus-input()`? Modificar `TextField` en `widgets.slint` añadiendo `public function focus_input() { ti.focus(); }` (2 líneas, no rompe nada — otros widgets pueden usarlo) y llamar `tf.focus_input()` desde el `PaletteDialog` en `init` y cuando cambie `Backend.palette-open` (`changed palette-open` no existe en propiedad de otro componente? `property <bool> was-open: false; changed was-open => { if (was-open) input.focus_input(); }` con `was-open: Backend.palette-open` binding — al montarse `PaletteDialog` con `if Backend.palette-open:` `init` basta porque se crea al abrirse!). Como `if Backend.palette-open: PaletteDialog` se instancia en el momento de abrir, su `init => { input.focus_input(); }` se ejecuta en cada apertura. Añadir `public function focus_input() { ti.focus(); }` a `TextField` en `widgets.slint` es limpio y útil también para filtro.
    - Bajo el campo, `ListView` con `for item[i] in Backend.palette-items` mostrando título (13px) y hint (11px tenue), selección `i == root.selected-idx` con fondo `Theme.selection` o `Theme.hover`, clic en fila `Backend.palette-run-id(item.id)` (ejecuta y cierra en controller `B().set_palette_open(false)`).
    - Manejo de flechas y Enter/Escape: `FocusScope` raíz o `key-pressed` en el overlay? El foco está dentro del `TextInput` de `TextField`, que consume flechas? `TextInput` de una línea no consume Up/Down ni Escape — capturar en `FocusScope` ancestro del diálogo mediante `capture-key-pressed(event)` (Slint `FocusScope` soporta `capture-key-pressed` igual que en `app.slint`!): envolver contenido de `PaletteDialog` en `FocusScope` con `capture-key-pressed(event)`:
      - `Key.UpArrow` → `root.sel = max(0, root.sel - 1); EventResult.accept`
      - `Key.DownArrow` → `root.sel = min(items.length - 1, root.sel + 1); EventResult.accept`
      - `Key.Return` → si `items.length > 0 && sel < items.length` `Backend.palette-run-id(items[sel].id)`; accept.
      - `Key.Escape` → `Backend.palette-close()`; accept.
      - Resto reject (para que el `TextInput` reciba letras).
      - Al cambiar query (`edited`) poner `root.sel = 0` y avisar `Backend.palette-query-changed(t)`.
      - Verificar nombres de constantes `Key` en Slint 1.19: en `app.slint` se usa `Key.F2`, `Key.Return`? Comprobar con grep `Key.` en `ui/` o compilación — en Slint los nombres son `Key.UpArrow`, `Key.DownArrow`, `Key.Return`, `Key.Escape` (estándar Slint; si alguno difiere el compilador Slint lo indica y se corrige en build).
- Atajos en `app.slint` `capture-key-pressed`:
  - **Siempre primero** (antes del guard de `explorer-text-input-focused`):
    - Si `Backend.palette-open`: dejar que el `FocusScope` interno gestione o capturar Escape → `Backend.palette-close()`. Como `capture-key-pressed` de `AppWindow` corre antes que el interno, si `Backend.palette-open` devolvemos `EventResult.reject` para todos excepto Escape? Si devolvemos `reject` los eventos bajan al `FocusScope` interno que acepta flechas/Enter/Escape. ¡Simplemente si `Backend.palette-open || Backend.treemap-open` → `EventResult.reject` al principio del `capture-key-pressed` global para que el modal se encargue de sus teclas!
    - `if event.modifiers.control && (event.text == "k" || event.text == "K")` → si ningún modal bloqueante (`Backend.dialog == "" && !Backend.job-editing && !Backend.compare-open && !Backend.plan-open`) abrir `Backend.palette-show()` y accept.
    - Atajos de explorador adicionales (cuando no hay modales y `Backend.page == 0` y `!Backend.explorer-text-input-focused`): `Ctrl+T` (`event.modifiers.control && event.text == "t"`), `Ctrl+W` (`event.modifiers.control && event.text == "w"`), `Ctrl+F5` (`event.text == Key.F5 && event.modifiers.control` — antes del `else if event.text == Key.F5` de copiar! Orden de condiciones crucial para que Ctrl+F5 no dispare Copiar), `Ctrl+D` (favorito), `Alt+Left`/`Alt+Right` (`event.modifiers.alt && event.text == Key.LeftArrow` — verificar nombre de tecla Slint `Key.LeftArrow`/`RightArrow`).

- [ ] **Step 1: Añadir `public function focus_input()` en `widgets.slint`, structs/props/callbacks en `types.slint`/`backend.slint`, `ui/palette.slint` y montaje + teclado en `app.slint`.**
- [ ] **Step 2: Implementar construcción de catálogo, ranking con `rank_commands` y despacho por `id` en `controller.cpp` (verificar antes cómo crea `t->plan` y llama `show_plan` `run_job` para reutilizar exactamente su flujo seguro de preview).**
- [ ] **Step 3: Compilar app + tests, correr `ctest` 100 % y smoke test abriendo app.**
- [ ] **Step 4: Commit** `feat: add Ctrl+K command palette with fuzzy ranking`

---

### Task 8: Treemap interactivo de ocupación del remoto

**Files:**
- Create: `ui/treemap.slint` (`export component TreemapDialog`)
- Modify: `ui/types.slint` (`TreeCellRow { label: string, detail: string, x: float, y: float, w: float, h: float, shade: int, is-dir: bool, rel: string }`, `TreeItemRow { label: string, detail: string, rel: string, is-dir: bool }`)
- Modify: `ui/backend.slint` (props/callbacks treemap)
- Modify: `ui/app.slint` (importar, renderizar `TreemapDialog` cuando `Backend.treemap-open`, incluir en bloqueo de atajos globales)
- Modify: `src/controller.cpp` (escaneo BFS en background, construcción de celdas por `focus_rel` sin re-escanear, drill-down/back/open, cancelar)

**Interfaces `Backend`:**
- `in property <bool> treemap-open: false, treemap-busy: false;`
- `in property <string> treemap-title, treemap-status, treemap-crumbs;`
- `in property <[TreeCellRow]> treemap-cells;`
- `in property <[TreeItemRow]> treemap-top-items;` (los 12 ítems más grandes de la vista actual, para panel lateral legible)
- callbacks:
  - `treemap-open-pane(int side)` → abre Treemap del panel `side` (si `drives_view` y path vacío → toast `"Abre una carpeta o remoto para ver su mapa de ocupación."` o permitir vista de unidades? Para vista de unidades local usar ruta `C:/`? Mejor si `drives_view()` → toast explicando que seleccione una carpeta).
  - `treemap-close()` (cierra y cancela escaneo activo `treemap_cancel_->store(true)`).
  - `treemap-cancel()` (cancela solo escaneo en curso pero mantiene abierto diálogo mostrando parcial acumulado hasta cancel).
  - `treemap-drill(string rel)` (entra en carpeta `rel` relativa al root del escaneo — `rel` vacío = volver a raíz).
  - `treemap-up()` (sube un nivel: `focus_rel` = `parent_path(focus_rel)` — cuidado `parent_path` de `rclone.cpp` sirve para rutas con `/`? Probar `up_path(false, focus_rel)` en `vfs.cpp` helper `parent_rel_path(rel)` puro testeado: último `/` o `""`).
  - `treemap-open-in-pane()` (navega el panel `treemap_side_` a `root_spec` unido con `focus_rel`: `focus_rel.empty() ? root_spec : join_path(root_spec, focus_rel)` y cierra treemap).

**Flujo `controller.cpp`:**
- Estado miembro: `std::string tm_root_spec_, tm_focus_rel_; int tm_side_ = 0; uint64_t tm_gen_ = 0; std::shared_ptr<std::atomic<bool>> tm_cancel_; std::vector<Entry> tm_files_;` y modelos Slint `tm_cells_model_` (`VectorModel<TreeCellRow>`) y `tm_top_model_` (`VectorModel<TreeItemRow>`) enlazados en `start()`.
- `treemap_open_pane(side)`:
  - Validar carpeta (`!p.drives_view()`, `p.spec()` no vacío). `tm_side_ = side; tm_root_spec_ = p.spec(); tm_focus_rel_.clear(); tm_files_.clear(); tm_gen_++;`
  - `B().set_treemap_open(true)`, `treemap_title = "Ocupación de " + tm_root_spec_`, `treemap_crumbs = tm_root_spec_`, lanzar escaneo `start_treemap_scan()`.
- `start_treemap_scan()`:
  - Cancela anterior, `gen = ++tm_gen_`, `tm_cancel = make_shared<atomic<bool>>(false)`, `B().set_treemap_busy(true)`, status `"Explorando carpetas…"`.
  - `spawn` llama `bfs_walk_files(tm_root_spec_ snapshot, list_fn (usar `rc_.list` — `rc_` thread-safe en CLI vía `run_cli`), keep all, 200000, cancel_flag, on_progress throttled 500ms posteando `treemap-status` solo si `tm_gen_` sigue igual)`.
  - `post` al terminar: si `tm_gen_ != gen || !B().get_treemap_open()` → descartar (o conservar parcial si cancelado manualmente y gen coincide: guardamos `tm_files_ = wr.files` incluso al cancelar si `tm_gen_ == gen` para que puedas inspeccionar lo ya encontrado, mostrando `"Escaneo parcial (cancelado)"` en status). Si completado sin truncar → `treemap-status = format_size(total) + " en " + std::to_string(files.size()) + " archivos (" + std::to_string(dirs) + " carpetas)"`; si `wr.truncated` añadir `" (límite alcanzado, resultado parcial)"`.
  - Llamar `rebuild_treemap_view()` (calcula `children = tree_children_for_prefix(tm_files_, tm_focus_rel_)`, luego `cells = squarify_layout(children, 0, 0, 1000, 560, 1100)`).
- `rebuild_treemap_view()`:
  - Llena `TreeCellRow` con `x,y,w,h` en 0..1000 / 0..560, `detail = format_size(size)`, `shade`, `is_dir`, `rel`. Para que en celdas pequeñas el texto no se amontone: en Slint `if cell-w-pixels > 60px` mostrar `label` y `if cell-w-pixels > 80px` `detail` — en Slint dentro de un `for` con posiciones relativas al contenedor se puede usar `self.width`/`parent.width` o calcular en C++ prop `show-text`? Cada Rectangle del repeater conoce su propio `width` (`root.width * c.w / 1000`) → en Slint un Rectangle hijo `Rectangle { x: self.w ... }` — usar contenedor local con `property <bool> roomy: rect.w > 90px` donde `rect` es el rectángulo de la celda → `text` solo se pinta si `rect.width > 70px` y `rect.height > 24px`! Eso se adapta al tamaño real en pantalla, perfecto.
  - Color de celda por `shade` (0..7): funciones Slint puras en `treemap.slint` `function cell-color(shade: int, is-dir: bool) -> color` con paleta sobria de tonos del tema (`Theme.accent` con alphas o tonos mezclados `Theme.accent.mix(...)` — mantener con `Theme.accent.with-alpha(0.25 + ...)` o colores fijos armoniosos hex como `#2b6cb0`, `#3182ce`, `#38b2ac`, `#805ad5`, `#4a5568` etc. que funcionen en modo oscuro y claro con buen contraste de texto blanco oscuro? Tema claro/oscuro cambia — usar `Theme.accent` con diferentes alphas sobre fondo `Theme.surface2` es seguro para contraste en ambos temas: capas superpuestas de fondo `Theme.surface2` y rectángulo interior con `background: Theme.accent.with-alpha(...)`? El `Text` dentro usaría `Theme.text` — al ser alpha sobre `Theme.surface` el contraste con `Theme.text` se mantiene legible! Usar fondo de celda `Theme.accent.with-alpha(0.12 + 0.05 * shade)` con borde `Theme.bg` de 2px entre celdas — estética tipo WinDirStat limpia en ambos temas y texto `Theme.text` siempre legible).
  - Rellena `treemap-top-items` con hasta 12 elementos ordenados por `size` descendente de `tree_children_for_prefix(...)` — clic en fila de panel lateral: si `is_dir` llama `treemap-drill(item.rel)` (mismo callback) — así se puede navegar sin hacer clic fino en rectángulo pequeño. Añadir `callback treemap-open-rel(string rel)` para items de lista lateral.
  - Clic en celda: `TouchArea` con `clicked` → si `c.is-dir` `Backend.treemap-drill(c.rel)`; `double-clicked` en celda de directorio también drill; botones claros `"Subir"` (`treemap-up`), `"Abrir en panel"` (`treemap-open-in-pane`), `"Volver al inicio del mapa"` (`treemap-drill("")`) y breadcrumb texto `treemap_crumbs` (`tm_root_spec_ + (tm_focus_rel_.empty() ? "" : " / " + tm_focus_rel_)`).
  - Al hacer drill-down **no** se vuelve a escanear red: se usa `tm_files_` ya en memoria (instantáneo). Indicar en status que los tamaños son sobre el escaneo guardado en memoria.

- [ ] **Step 1: Añadir structs `TreeCellRow`/`TreeItemRow`, props/callbacks y `ui/treemap.slint`.**
  - Posicionamiento en Slint: contenedor `Rectangle` (`id: canvas`) de ancho/alto conocidos dentro de layout (`vertical-stretch: 1; horizontal-stretch: 1; clip: true;`), dentro `for c in Backend.treemap-cells: Rectangle { x: canvas.width * c.x / 1000; y: canvas.height * c.y / 560; width: max(0px, canvas.width * c.w / 1000 - 2px); height: max(0px, canvas.height * c.h / 560 - 2px); ... }` (en Slint `for` repeater posicionado con `x`/`y` sin layout padre — `canvas` es un `Rectangle` normal sin `HorizontalLayout` así que hijos usan posiciones absolutas `x`/`y` libremente — verificar que Slint no exija layout cuando solo hay un repeater: un `Rectangle` con `for` sin `Layout` es patrón habitual de Slint y pinta en coordenadas relativas). Confirmar compilando.
- [ ] **Step 2: Implementar lógica en `controller.cpp` y enlazar atajo/comandos (botón `"Mapa"` o entrada en paleta + botón compacto en barra de filtro junto a `"Calcular tamaños"` — poner botón `"Mapa"` compacto junto a tamaños en barra del panel para acceso directo visible, además de paleta).**
- [ ] **Step 3: Compilar app + tests y ejecutar `ctest` → 100 % PASS.**
- [ ] **Step 4: Commit** `feat: add interactive treemap occupancy explorer`

---

### Task 9: Versión 1.8.0, notas, documentación y verificación local completa

**Files:**
- Modify: `CMakeLists.txt` (`project(RcloneLite VERSION 1.8.0 LANGUAGES CXX RC)`)
- Modify: `installer/RcloneLite.iss` (`#define AppVersion "1.8.0"`)
- Modify: `resources/app.rc` (`FILEVERSION 1,8,0,0`, `PRODUCTVERSION 1,8,0,0`, strings `"1.8.0"`)
- Modify: `README.md` (nombres/URLs `1.8.0` y añadir filas de Explorador Pro en tabla Funciones: pestañas, favoritos, Ctrl+K, Treemap, caché/tamaños/búsqueda)
- Modify: `RELEASE_NOTES.md` (`# Rclone Lite 1.8.0` en español con lo nuevo del explorador, nota de que los trabajos/programación y la 1.7 no cambian de comportamiento salvo mejoras del explorador, instrucciones para 1.7.0 detectarla sola al arrancar o Ajustes → Buscar actualizaciones, y para 1.6.x/1.7.0 abiertas usar Buscar actualizaciones)
- Modify: `AGENTS.md` (mencionar módulos puros `vfs.cpp`/`explorer_store.cpp`, `TabSet` y regla de búsqueda por `tab_id` en callbacks de paneles)

- [ ] **Step 1: Aplicar cambios de versión y textos.**
- [ ] **Step 2: Ejecutar `C:\Users\GonzaloCN\AppData\Local\Temp\opencode\verify-release.bat`** (configura CMake para 1.8.0, compila Release completo, `ctest` con `RCLONE_EXE` real y `RCLONE_LITE_TEST_TASK_SCHEDULER=1`, compila `dist\RcloneLite-Setup-1.8.0.exe`). Esperado: código 0, 100 % tests passed, instalador generado.
- [ ] **Step 3: Smoke test del ejecutable 1.8.0 en `APPDATA` temporal aislado** (abrir, crear pestañas? Al menos arranque 10 s sin errores en `errors.log`, cierre limpio y `explorer.json` guardado sin corrupción; verificar con `json::accept` vía PowerShell `ConvertFrom-Json` que `explorer.json` es JSON válido con pestañas y favoritos).
- [ ] **Step 4: Commit** `chore: release 1.8.0`.

---

### Task 10: Revisión independiente, CI en PR, merge a `main` y release `v1.8.0`

- [ ] **Step 1: Revisión de rama completa con subagente `reviewer`** (`git diff main...HEAD`) enfocada en: seguridad con selección oculta/rutas de búsqueda, ciclos de vida de pestañas cerradas con threads en vuelo, escapes PowerShell, geometría treemap, memoria/tamaño de BFS sobre remotos grandes, y regresiones de UI/atajos existentes. Corregir Critical/Important con tests RED→GREEN y repetir verificación completa.
- [ ] **Step 2: Subir rama `feat/hito2-explorer-pro-i-1.8.0` con helper de token de `gh` (sin persistir credenciales) y abrir PR contra `main`.**
- [ ] **Step 3: Esperar CI (`gh pr checks <n> --watch`) hasta `pass`.** Si falla, leer logs con `gh run view --log-failed`, corregir con tests y subir commit.
- [ ] **Step 4: Fusionar PR (`gh pr merge <n> --merge --delete-branch`), actualizar `main` local con `git pull --ff-only`, crear tag anotado `v1.8.0` con `-c user.name`/`-c user.email` y empujar tag `v1.8.0`.**
- [ ] **Step 5: Vigilar run del tag (`gh run watch <run_id> --exit-status`) y al terminar verificar:**
  - `https://api.github.com/repos/GonzaloCN-Dev/rclone-lite/releases/latest` → `tag_name == "v1.8.0"`, `draft == false`, `prerelease == false`, assets `RcloneLite-Setup-1.8.0.exe` y `.exe.sha256` en URLs exactas de GitHub.
  - Compilar sondeador `updater.cpp` con `APP_VERSION="1.7.0"` (el updater de la versión 1.7.0 recién publicada, igual código pero representamos a las instancias 1.7.0 reales comprobando `is_newer(r.version, "1.7.0")`) y ejecutarlo en vivo → confirmar `ok=1 version=1.8.0 is_newer_vs_1.7.0=1 sha256_len=64`.
- [ ] **Step 6: Informe final en español** con enlaces, pruebas, decisiones tomadas (`Rulings`) y cómo se actualiza automáticamente desde 1.7.0 / 1.6.0.
