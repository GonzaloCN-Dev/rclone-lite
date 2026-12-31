# Hito 1 — Motor RC, cola unificada y concurrencia segura (Release 1.7.0) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Publicar Rclone Lite **1.7.0** con ejecución paralela real de tareas (slots multi-proceso seguros), cola unificada con pausa/prioridad, motor `rclone rcd` opcional con fallback CLI, control de velocidad en vivo, descargador opt-in de `rclone.exe` verificado, perfiles de `rclone.conf` y cifrado de config — verificado localmente y en GitHub Actions y publicado como tag `v1.7.0` para que la app 1.6.0 la detecte automáticamente.

**Architecture:** Se añade WinHTTP nativo para cliente RC contra un proceso local `rclone rcd` autenticado en `127.0.0.1`; las transferencias sencillas elegibles corren asíncronas dentro de `rcd` (`_async` + `_group` para stats aisladas) mientras simulaciones, `bisync`, Drive `auto_tune` y flags complejos siguen en procesos CLI hijo (que también corren en paralelo gracias a slots de mutex). Una sola cola (`Controller` + planificador puro `QueueScheduler`) despacha `Task` en paralelo hasta `max_parallel_jobs`, conservando los `Step` de cada tarea en secuencia y el formato de `queue.json` 1.6.0.

**Tech Stack:** C++20, Slint 1.19.0 (`winit-software`), nlohmann/json 3.12.0, WinHTTP (`winhttp.lib`), DPAPI (`crypt32.lib`), CNG (`bcrypt.lib`), Windows named mutexes, CMake/Ninja con Build Tools 2022, rustup stable (MSVC), Inno Setup 6, `gh` CLI.

**Spec:** `docs/superpowers/specs/2026-12-31-rclone-viewer-esteroides-design.md` (secciones 4, 6, 7 Hito 1 y 9 aplican a este plan; Hito 1 no incluye versionado `--backup-dir` de Hito 4, watchers, serve ni MCP).

## Global Constraints

- Windows 10/11 x64 únicamente; interfaz y strings de usuario nuevos en español; archivos UTF-8 (CMake ya pasa `/utf-8`).
- Compatibilidad de datos: campos JSON nuevos **siempre opcionales con defaults** en `options_from_json`/`Store` y tolerados si faltan; un `queue.json` creado por 1.6.0 se reanuda sin pérdidas y con el mismo esquema (`{title, route, mode, job_id, trigger, steps[]}`).
- Prohibido `slint.h` o `Backend` en cualquier `.cpp` añadido a `RcloneLiteLogicTests` (ese target enlaza solo módulos puros: `diagnostics`, `platform`, `proc`, `rclone`, `scheduler`, `store` + nuevos puros `secrets`, `passwords`, `slots`, `rc`, `daemon`, `queue`).
- Librerías nativas vinculadas en `CMakeLists.txt` a **ambos** targets de prueba y app cuando se usan en módulos de tests: `winhttp`, `crypt32`, `bcrypt`.
- `run_process` nunca usa `_putenv_s` para secretos: secretos de entorno se pasan únicamente en `RunProcessOptions.env_overrides` mediante bloque de entorno privado solo para ese `CreateProcessW`.
- `rcd` SIEMPRE escucha solo en `127.0.0.1`, con usuario/clave aleatorios y **sin** `--rc-no-auth`, con `--rc-job-expire-duration=1h`. Clave solo en memoria, nunca en logs ni en JSON de configuración.
- Previews `dry_run` con plan, `bisync` y transferencias con `auto_tune` activo hacia/desde Google Drive (cuando aplique en `run_transfer`) corren por **CLI** para conservar exactamente el comportamiento de simulación, conflictos y flags actuales.
- Pool de slots: 16 mutexes fijos `Local\RcloneLiteSlot1`…`Local\RcloneLiteSlot16` adquiridos con espera acotada (`WaitForSingleObject`), tratando `WAIT_ABANDONED` como adquisición exitosa. Nunca semáforo con nombre.
- No hacer `git push` a `main` directamente sin pasar por CI: trabajar en rama `feat/hito1-engine-1.7.0`, abrir PR para que corra CI, fusionar a `main` con CI en verde y empujar tag `v1.7.0` (el usuario autorizó explícitamente subir a GitHub y publicar la release).
- Commits locales con identidad puntual `-c user.name="Gonzalo Cruz Nuñez" -c user.email="360554888+GonzaloCN-Dev@users.noreply.github.com"` (el Git local no tiene identidad global configurada).
- Entorno local: Rust se instala en `%USERPROFILE%\.cargo\bin`; `rclone.exe` de pruebas portable en `C:\Users\GonzaloCN\AppData\Local\Temp\opencode\tools\rclone.exe` (`v1.76.0` verificado por SHA-256). Para compilar/testear localmente:
  - `$env:Path = "$env:USERPROFILE\.cargo\bin;$env:Path"; cmd /c .\build.bat`
  - Recuerda que `build.bat` NO reconfigura CMake si `build\build.ninja` existe: al añadir `.cpp` nuevos ejecutar siempre primero configuración explícita desde una shell con `vcvars64.bat` llamado (o borrar `build\CMakeCache.txt` antes de `build.bat`).
  - Tests con integración real: `$env:RCLONE_EXE = "C:\Users\GonzaloCN\AppData\Local\Temp\opencode\tools\rclone.exe"; ctest --test-dir build --output-on-failure` (dejar `RCLONE_LITE_TEST_TASK_SCHEDULER` sin definir salvo verificación específica de Task Scheduler).

## Review Focus

1. **Un mutex Win32 adquirido en el mismo thread se re-adquiere recursivamente aunque sea por otro handle:** tests de exclusión de `SlotLease` o `JobRun` deben adquirir desde **hilos distintos** (o procesos), nunca dos handles desde el hilo principal de test. (Pin: Task 3 test adquiere desde 2 threads.)
2. **Cierre de GUI con tareas RC activas:** si `rcd` muere (crash, cambio de perfil o salida) durante una transferencia RC, el sondeo `job/status` detecta error de conexión o cambio de `executeId` y termina la tarea como error claro sin colgar el hilo de trabajo ni bloquear cierre (máx. timeout 15 s en llamadas HTTP + comprobación de `g_alive` y `t->handle.killed()`). (Pin: Task 6/7 tests de transporte caído con mock y test real matando `rcd` durante `job/status` en integración local.)
3. **`extra_flags` y `auto_tune` Drive no deben degradar silenciosamente la velocidad ni perder flags:** `choose_execution_backend` devuelve `cli_child` si `opt.extra_flags` contiene flags fuera de la lista blanca o si el auto-tune de Drive añadiría `--drive-pacer-*`. (Pin: Task 6 tests unitarios sobre cada condición.)
4. **Dos procesos (`--run-due-jobs` y GUI) guardando `Store` a la vez:** si ambos actualizan trabajos distintos o el historial, tras guardar deben conservarse ambos estados/historiales; `.tmp` nunca colisiona. (Pin: Task 4 test de concurrencia real con dos hilos y dos objetos `Store` separados guardando en el mismo `APPDATA` temporal.)
5. **Cancelación de una tarea encolada o en ejecución mixta:** cancelar tarea pendiente la saca de `pending_` y llama `on_done(false, true, "")` una sola vez; cancelar tarea activa CLI mata su `ProcessHandle` y cancelar tarea activa RC envía además `job/stop` para su `jobid` actual y detiene el bucle de pasos. (Pin: Task 10 test unitario de `QueueScheduler` para pendiente/cola en pausa y verificación manual/local de cancelación en tests.)

---

### Task 1: `RunProcessOptions` con timeout y entorno privado por proceso

**Files:**
- Modify: `src/proc.h` (estructura `RunProcessOptions` y nuevo parámetro opcional al final de `run_process`)
- Modify: `src/proc.cpp` (bloque de entorno Unicode privado y espera con timeout)
- Create: `tests/test_assert.h` (helper `inline void test_require(bool cond, const char *msg)` que imprime a `std::cerr` y hace `std::exit(1)` al fallar)
- Create: `tests/proc_tests.cpp` (`void run_proc_tests()`)
- Modify: `tests/logic_tests.cpp` (declarar y llamar a `run_proc_tests()` antes del `return 0;`)
- Modify: `CMakeLists.txt` (añadir `tests/proc_tests.cpp` a `RcloneLiteLogicTests` y enlazar `winhttp` `crypt32` `bcrypt` a `RcloneLiteLogicTests` y `RcloneLite`)

**Interfaces:**
- Produces:
  ```cpp
  struct RunProcessOptions {
      int timeout_ms = 0; // 0 = esperar indefinidamente (comportamiento actual)
      std::vector<std::pair<std::wstring, std::wstring>> env_overrides; // solo para ese proceso hijo
  };
  // Construye el bloque Unicode KEY=VALUE\0...\0 (ordenado case-insensitive, doble NUL final).
  std::wstring build_environment_block(
      const std::vector<std::pair<std::wstring, std::wstring>> &overrides);
  ProcessResult run_process(const std::string &exe, const std::vector<std::string> &args,
                            const LineCallback &on_stdout = {}, const LineCallback &on_stderr = {},
                            ProcessHandle *handle = nullptr,
                            const RunProcessOptions &options = {});
  ```
- Detalles de implementación: si `env_overrides` está vacío y `timeout_ms == 0` comportamiento idéntico a hoy (`lpEnvironment = nullptr`, `INFINITE`). Si `env_overrides` no está vacío, leer entorno padre con `GetEnvironmentStringsW()`, fusionar reemplazando claves existentes case-insensitive (`_wcsicmp`), ordenar por clave `_wcsicmp`, serializar como `std::wstring` terminado en `\0\0` y pasarlo a `CreateProcessW` con `CREATE_UNICODE_ENVIRONMENT` y `lpEnvironment = block.data()` (liberar el bloque devuelto por `GetEnvironmentStringsW` con `FreeEnvironmentStringsW`). Con `timeout_ms > 0`, esperar con `WaitForSingleObject(pi.hProcess, 100)` en bucle hasta deadline (`GetTickCount64()`); si expira y no se había matado antes, llamar `handle->kill()` o `TerminateProcess(pi.hProcess, 1)` y marcar `timed_out` en el código de salida (devolver `exit_code = -2` si el proceso no devolvió otro ya; documentar `-2` como timeout en comentario de `proc.h`). Asegurar cierre de handles sin fugas y espera de hilos lectores tras terminar proceso.

- [ ] **Step 1: Escribir tests que fallan en `tests/proc_tests.cpp`**
  - `build_environment_block({{L"FOO", L"bar"}, {L"foo", L"baz"}})` no contiene claves duplicadas (`FOO` o `foo` aparece una vez con valor `baz`) y termina en `L'\0'` doble.
  - Lanzar `powershell.exe` (`-NoProfile -Command "$env:RCLONE_TEST_ONLY_VAR"`) sin overrides → stdout no contiene `secreto_xyz`.
  - Lanzar el mismo comando con `env_overrides = {{L"RCLONE_TEST_ONLY_VAR", L"secreto_xyz"}}` → stdout contiene `secreto_xyz`, y **después** de terminar ese proceso, una segunda llamada `run_process` **sin** overrides ya NO ve `secreto_xyz` (demuestra que el entorno del padre no fue mutado).
  - Lanzar `powershell.exe -NoProfile -Command "Start-Sleep -Seconds 10"` con `timeout_ms = 500` → devuelve en < 5000 ms con `exit_code != 0`.
- [ ] **Step 2: Reconfigurar CMake y compilar para ver fallo de enlace/compilación**
  - Desde shell VS (`call "%VS%\VC\Auxiliary\Build\vcvars64.bat"`), con `$env:Path` incluyendo cargo y CMake/Ninja de VS: `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release` y `cmake --build build --target RcloneLiteLogicTests`.
  - Esperado: error porque `run_proc_tests`/`build_environment_block` no existen o no se cumplen aún.
- [ ] **Step 3: Implementar `RunProcessOptions` y helpers en `src/proc.h` y `src/proc.cpp`**
- [ ] **Step 4: Ejecutar `build\RcloneLiteLogicTests.exe` directamente y confirmar que pasa (incluyendo los tests previos que imprime al final).**
- [ ] **Step 5: Commit** `feat: add per-process environment overrides and timeout to run_process`

---

### Task 2: Secretos DPAPI, redacción y funciones CNG (`secrets`, `passwords`)

**Files:**
- Create: `src/secrets.h`, `src/secrets.cpp`
- Create: `src/passwords.h`, `src/passwords.cpp`
- Create: `tests/secrets_tests.cpp` (`void run_secrets_tests()`)
- Modify: `tests/logic_tests.cpp` (llamada a `run_secrets_tests()`)
- Modify: `CMakeLists.txt` (añadir los 2 `.cpp` y `tests/secrets_tests.cpp` a `RcloneLite` y los puros a `RcloneLiteLogicTests`)

**Interfaces:**
- Produces en `namespace rl`:
  - En `secrets.h`:
    - `std::string dpapi_protect(const std::string &plain)` → devuelve base64 del blob DPAPI (flags `CRYPTPROTECT_UI_FORBIDDEN`, entropía constante `RcloneLite.v1` en bytes); `""` si falla o input vacío (input vacío → `""`).
    - `std::optional<std::string> dpapi_unprotect(const std::string &b64)` → `std::string` descifrado (puede ser `""` solo si se protegió vacío, pero `dpapi_protect("")` devuelve `""` así que `nullopt` indica fallo o blob inválido).
    - `std::string redact_secrets(const std::string &text)` → sustituye valores tras `--password`, `--rc-pass`, `--password-command`, `RCLONE_CONFIG_PASS=`, campos JSON/INI `"token": "..."`, `"pass":`, `"password":`, `"secret":`, `"key":` (case-insensitive) por `***REDACTED***` y reescribe credenciales en URLs `scheme://user:pass@host` como `scheme://***REDACTED***@host`. Conserva el resto del texto legible.
  - En `passwords.h`:
    - `std::string random_hex(size_t nbytes)` → 2*n hex chars minúsculas vía `BCryptGenRandom(nullptr, ..., BCRYPT_USE_SYSTEM_PREFERRED_RNG)`.
    - `std::string sha256_hex(const std::string &data)` y `std::string sha256_file_hex(const std::string &path)` vía CNG.
    - `std::string pbkdf2_sha256_b64(const std::string &password, const std::string &salt, int iterations)` (`BCryptDeriveKeyPBKDF2`, salida 32 bytes en base64).
    - `bool constant_time_equals(const std::string &a, const std::string &b)` (`CRYPTO_BUFFER` compare simple XOR acumulado sin salir antes de tiempo).
- En `CMakeLists.txt`: añadir a los `.cpp` `#pragma comment(lib, "crypt32.lib")` / `"bcrypt.lib"` **además** de enlazar en `CMakeLists.txt` para que no haya duda.

- [ ] **Step 1: Tests que fallan en `tests/secrets_tests.cpp`**
  - Round-trip: `s = "token con ñ y símbolos $%&"` → `auto back = dpapi_unprotect(dpapi_protect(s)); test_require(back && *back == s, ...)`; el blob base64 NO contiene la cadena original.
  - `dpapi_unprotect("no-es-base64-valido-!!!")` devuelve `std::nullopt` sin lanzar excepción.
  - `redact_secrets` sobre muestra que contiene `--rc-pass=SuperSecret123`, `"password": "Hunter42"`, `https://user:ClavePrivada@nas.local:8080` y `RCLONE_CONFIG_PASS=abc` → la salida no contiene `SuperSecret123`, `Hunter42`, `ClavePrivada` ni `=abc`, y conserva `--rc-pass=`, `"password":` y `https://` y `nas.local`.
  - `random_hex(16)` tiene 32 caracteres hex, y dos llamadas seguidas producen valores distintos.
  - Vector conocido PBKDF2-HMAC-SHA256 (RFC 7914 / estándar): password `"password"`, salt `"salt"`, iteraciones `1` → hex de los primeros bytes `120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b` (comprobar calculando bytes con `dpapi`? No: comparar hash `sha256` o base64 decodificado — decodificar `pbkdf2_sha256_b64` en test con helper pequeño o añadir función `pbkdf2_sha256_raw` interna pública que devuelve `std::string` de bytes crudos y `pbkdf2_sha256_b64` encima; test usa `raw` para comparar hex exacto).
  - `constant_time_equals("abc", "abc")` true, `("abc", "abd")` false, `("abc", "ab")` false.
- [ ] **Step 2: Reconfigurar CMake, compilar y ver fallo** (faltan funciones).
- [ ] **Step 3: Implementar `secrets` y `passwords`** (con `#pragma comment(lib, ...)`). DPAPI usa `DATA_BLOB` con puntero no const-cast problemático (`const_cast<BYTE*>` sobre `blob.pbData` permitido por API Win32).
- [ ] **Step 4: Ejecutar `RcloneLiteLogicTests.exe` → PASS.**
- [ ] **Step 5: Commit** `feat: add DPAPI secrets, secret redaction and CNG crypto helpers`

---

### Task 3: Pool de slots de mutex, locks por Job y lock de Store (`slots`)

**Files:**
- Create: `src/slots.h`, `src/slots.cpp`
- Create: `tests/slots_tests.cpp` (`void run_slots_tests()`)
- Modify: `src/rclone.cpp` (eliminar la adquisición de `Local\RcloneLiteTransferInProgress` en `run_transfer`; `transfer_lock_busy()` pasa a llamar a `any_transfer_slot_busy()`)
- Modify: `src/rclone.h` (si hace falta documentar que la exclusión la aporta `SlotLease`)
- Modify: `tests/logic_tests.cpp`, `CMakeLists.txt`

**Interfaces:**
- Produces en `namespace rl`:
  ```cpp
  // RAII para un mutex con nombre Win32; movable, no copiable. Válido solo si valid().
  class NamedMutexLock {
  public:
      NamedMutexLock() = default;
      // Espera hasta timeout_ms (0 = sondeo único sin espera; -1 = infinito). Recupera WAIT_ABANDONED.
      static std::optional<NamedMutexLock> acquire(const std::wstring &name, int timeout_ms);
      bool valid() const;
      void reset();
      ~NamedMutexLock(); // ReleaseMutex + CloseHandle solo si era propietario
      NamedMutexLock(NamedMutexLock &&o) noexcept;
      NamedMutexLock &operator=(NamedMutexLock &&o) noexcept;
      // non-copyable
  };
  // Adquiere el primer Slot1..Slot<max_parallel> libre entre 1 y max_parallel (1..16).
  // Reintenta cada 200 ms hasta timeout_ms (-1 infinito), abortando antes con false si cancel->load().
  std::optional<NamedMutexLock> acquire_transfer_slot(int max_parallel, int timeout_ms,
                                                      const std::atomic<bool> *cancel);
  // Intenta adquirir y liberar Slot1..Slot16 sin espera; devuelve true si ALGUNO está ocupado por otro proceso/hilo.
  bool any_transfer_slot_busy();
  std::wstring job_run_mutex_name(const std::string &job_id); // "Local\\RcloneLiteJobRun_" + 16 hex FNV-1a 64 del job_id
  std::wstring store_lock_mutex_name(); // L"Local\\RcloneLiteStoreLock"
  ```
- Implementación: `NamedMutexLock` guarda `HANDLE` y `bool owned`; constructor de movimiento transfiere ownership y pone `o.h_ = nullptr, o.owned_ = false`. En `acquire` usa `CreateMutexW(nullptr, FALSE, name.c_str())`, espera con `WaitForSingleObject(h, timeout_ms)` en trozos de 100 ms cuando `timeout_ms < 0` o `> 100` para respetar cancelación en la capa de slot (en `acquire_transfer_slot` se llama a `acquire` con `timeout_ms=0` en bucle con `Sleep(200)` comprobando `cancel`). `any_transfer_slot_busy()` prueba `acquire(L"Local\\RcloneLiteSlot" + std::to_wstring(i), 0)` para i=1..16 (desde el hilo llamador — cuidado: si el hilo llamador mismo ya posee un Slot por el que pasa `any_transfer_slot_busy()`, para ese Slot la adquisición desde el mismo thread devolvería éxito recursivo y lo liberaría una vez manteniendo la propiedad original intacta; funciona bien para saber si OTROS procesos/hilos ocupan slots, salvo que todos los 16 estuvieran ocupados por hilos diferentes y el llamador posea 0 → devuelve true correctamente).

- [ ] **Step 1: Tests que fallan en `tests/slots_tests.cpp`** (usando hilos separados para propiedad Win32 real):
  - Desde `thread A` adquiere `Slot3` y mantiene vivo hasta que otro `thread B` verifica `acquire(...Slot3, 0)` devuelve `nullopt` y `acquire(L"Local\\RcloneLiteSlot4", 0)` sí adquiere.
  - Tras terminar `thread A` sin llamar `reset()` (destrucción normal del RAII), `Slot3` se vuelve adquirible desde `thread B`.
  - Prueba de abandono real: lanzar un proceso hijo `powershell` que haga `Add-Type`? Más simple y fiable: en `thread A` llamar a `_exit` mataría el test — en su lugar probar `WAIT_ABANDONED` con un hilo que crea mutex propio y termina mediante `ExitThread(0)` (matando ese hilo C++ con `ExitThread` tras crear `CreateMutexW(TRUE, name)` sin liberar → el mutex queda abandonado y `acquire` desde `thread B` lo obtiene como válido). Hacer esto en un hilo nativo Win32 `_beginthreadex` para que `ExitThread` no corrompa destructores C++ del proceso (el thread ya salió de todas sus funciones C++ antes de `ExitThread`).
  - `job_run_mutex_name("abc")` es determinista, empieza por `Local\RcloneLiteJobRun_`, tiene longitud fija, y difiere de `job_run_mutex_name("abd")`.
  - `transfer_lock_busy()` ahora devuelve false cuando nadie posee slots y true cuando un `thread A` mantiene adquirido `Slot1` (mientras `max_parallel=1` está lógicamente lleno, `any_transfer_slot_busy` detecta `Slot1` ocupado).
- [ ] **Step 2: Verificar que falla al compilar.**
- [ ] **Step 3: Implementar `slots` y retirar mutex único en `rclone.cpp`** (`run_transfer` ya no abre `RcloneLiteTransferInProgress`; quitar también el parámetro/loop `lock_wait_seconds` de bloqueo interno dejando el campo en `TransferOptions` para compatibilidad de JSON pero sin mutex interno que serialice hilos).
- [ ] **Step 4: Ejecutar `RcloneLiteLogicTests.exe` → PASS.**
- [ ] **Step 5: Commit** `feat: add crash-safe multi-process transfer slots and per-job mutexes`

---

### Task 4: `Store` multi-proceso y nuevos ajustes de Hito 1

**Files:**
- Modify: `src/store.h` (campos nuevos en `Settings`; métodos `bool save_for_jobs(const std::vector<std::string> &job_ids)` y `void reload_from_disk()` si es útil)
- Modify: `src/store.cpp` (persistencia de nuevos campos, `.tmp` únicos por PID+contador, bloqueo `store_lock_mutex_name()` en guardados que rehacen todo y `save_for_jobs` que recarga de disco y fusiona solo estado de los jobs indicados + historial propio)
- Modify: `tests/logic_tests.cpp` (añadir asserts directos de round-trip y llamada `run_store_mp_tests()`)
- Create: `tests/store_mp_tests.cpp`

**Interfaces:**
- Nuevos campos en `Settings` con defaults exactos:
  ```cpp
  int max_parallel_jobs = 2;               // 1..8
  bool use_rc_daemon = true;
  bool use_managed_rclone = false;
  std::string rclone_managed_version = "v1.76.0";
  std::string rclone_config_path;          // vacío = config por defecto de rclone
  std::string rclone_config_pass_enc;      // DPAPI base64; solo si el usuario eligió recordar para fondo
  ```
- `Store::save()` (usado por GUI) adquiere `store_lock_mutex_name()` (hasta 5 s) y guarda los 4 archivos con `.tmp` únicos (`<name>.<pid>.<counter>.tmp`), conservando `.bak` solo si el actual es JSON válido (como hoy).
- `Store::save_for_jobs(const std::vector<std::string> &job_ids)` (usado al terminar jobs en procesos que pudieron coexistir con la GUI): adquiere el mismo mutex `StoreLock` (hasta 10 s), carga `jobs.json`/`history.json`/`mounts.json` **frescos del disco**, fusiona:
  - Para cada `job` local cuyo `id` está en `job_ids`: en la lista de disco se busca ese mismo `id` y se actualizan únicamente `last_run`, `last_status`, `schedule.last_run` y `schedule.enabled` si también cambió por esta ejecución (si el job no existe en disco — borrado por el usuario mientras corría — no se resucita en `jobs.json` de disco, pero su entrada de `history` sí se registra).
  - `settings` y `mounts` NO se tocan en disco (se conservan las versiones frescas leídas del disco).
  - `history`: prepend de las entradas en memoria local cuyo `time`/`job`/`destination` no aparezcan ya en el historial de disco (misma clave compuesta), recortando a `kMaxHistory` (500), y actualizando `this->history` en memoria al resultado fusionado. `jobs` en memoria del llamador también se actualiza con cambios de estructura de disco para los IDs ajenos.
  - Guarda los 4 ficheros con escritura atómica y libera mutex.

- [ ] **Step 1: Tests que fallan en `tests/store_mp_tests.cpp`**
  - Persistencia round-trip de los 6 campos nuevos de `Settings` y default cuando se carga un JSON de `settings.json` estilo 1.6 sin esos campos (`max_parallel_jobs == 2`, `use_rc_daemon == true`, `rclone_managed_version == "v1.76.0"`).
  - Aislamiento `APPDATA` temporal (igual patrón `_wputenv_s(L"APPDATA", ...)` del test existente — **ejecutar estos tests en subproceso?** Nota: `_wputenv_s` cambia el `APPDATA` de todo el proceso de tests; el test actual ya lo cambia y no lo restaura. Para no interferir, al final de `run_store_mp_tests()` restaurar el valor previo de `APPDATA` guardado antes del test, o ejecutar store_mp como primera operación tras guardar/restaurar `APPDATA` con RAII).
  - Test de concurrencia con dos `Store` en dos hilos sobre el mismo `APPDATA` temporal:
    - Hilo A carga `Store` (tiene job `J1` y `J2`), hilo B carga su propio `Store` (también `J1`, `J2`).
    - Hilo A modifica `J1.last_status = "error"` y añade `HistoryEntry{job="J1", time=...}` y llama `save_for_jobs({"J1"})`; simultáneamente Hilo B modifica `J2.last_status = "ok"` y añade `HistoryEntry{job="J2", ...}` y llama `save_for_jobs({"J2"})` (sincronizados con `std::barrier` o semáforo de inicio para que coincidan).
    - Tras join: recargar `Store fresh` desde disco → `J1.last_status == "error"`, `J2.last_status == "ok"` y en `fresh.history` aparecen las dos entradas. Repetir 20 iteraciones para cazar colisiones de `.tmp`.
  - Test de no resurrección: `Store A` guarda estado de `J1` tras borrar `J1` otro proceso en disco → `fresh.jobs` sigue sin `J1`.
- [ ] **Step 2: Compilar y ver fallo.**
- [ ] **Step 3: Implementar en `store.h`/`store.cpp`** (serialización de `Settings` en una función helper compartida por `save` y carga para no duplicar claves; `Settings` cargado con clamp `max_parallel_jobs` a `[1, 8]`).
- [ ] **Step 4: Ejecutar `RcloneLiteLogicTests.exe` → PASS.**
- [ ] **Step 5: Commit** `feat: make Store writes multi-process safe and persist engine settings`

---

### Task 5: `Rclone` con `--config` global y contraseña de config por entorno privado, sin mutex interno

**Files:**
- Modify: `src/rclone.h` (`set_config_path`, `set_config_pass`, `config_path()`, `config_pass()`, `will_auto_tune(src, dst, opt)` público para consultar elegibilidad, y ejecutor/proveedor de procesos inyectable opcional para tests: `using ProcessRunnerFn = std::function<ProcessResult(const std::string &, const std::vector<std::string> &, const LineCallback &, const LineCallback &, ProcessHandle *, const RunProcessOptions &)>; void set_process_runner_for_tests(ProcessRunnerFn fn);`)
- Modify: `src/rclone.cpp` (método interno `run_cli(args, on_stdout, on_stderr, handle) const` que añade `--config=<config_path_>` si no vacío a `args` y pasa `RunProcessOptions.env_overrides` con `RCLONE_CONFIG_PASS` si `config_pass_` no vacío, invocando `runner_` si inyectado o `run_process` normal)
- Modify: `src/scheduler.cpp` (aplicar `set_config_path` y `set_config_pass` en `run_scheduled_jobs_headless` según `store.settings`)
- Create: `tests/rclone_config_tests.cpp` (`void run_rclone_config_tests()`)
- Modify: `tests/logic_tests.cpp`, `CMakeLists.txt`

**Interfaces:**
- Produces en `Rclone`:
  - `void set_config_path(std::string p)` / `const std::string &config_path() const`
  - `void set_config_pass(std::string pass)` / `const std::string &config_pass() const`
  - `bool will_auto_tune(const std::string &src, const std::string &dst, const TransferOptions &opt) const` → devuelve exactamente la condición hoy inline en `run_transfer` (`auto_tune_ && (is_drive_spec(src) || is_drive_spec(dst)) && opt.extra_flags.find("--drive-pacer") == std::string::npos`).
  - `void set_process_runner_for_tests(ProcessRunnerFn fn)` (en tests permite capturar `args` y `RunProcessOptions` y devolver JSON simulado para `list`/`transfer`, sin proceso real).
- Detalle clave: `run_transfer` es función libre en namespace anónimo de `rclone.cpp`; pasarle el objeto `Rclone` ya la tiene (`const Rclone &rc`) → usar `rc.run_cli(args, {}, on_line, handle)` en vez de `run_process(rc.executable(), args, ...)` directo. En `run_cli`, append `--config=<path>` **después** de componer todos los flags (y sin alterar los índices `args[0], args[1], args[2]` usados por el chequeo `valid_path_spec(args[1])` antes de llamar a `run_cli`). Para subcomandos de `rclone config` (`create_remote`, `update_remote`, etc.) revisar cómo llaman hoy a `run_process`: hacer que TODOS los métodos de `Rclone` usen `run_cli` para que `--config` y `RCLONE_CONFIG_PASS` lleguen también a `config create/update/delete/dump/reconnect` y `listjson`/`about`/`link`/`mkdir`/`delete`/`check`/`mount`.

- [ ] **Step 1: Tests en `tests/rclone_config_tests.cpp`**
  - Con runner mock inyectado que captura `args` y `opts` y devuelve `ProcessResult{0, "[]", "", true}`:
    - Tras `set_config_path("C:\\mi config\\rclone.conf")` y `set_config_pass("ClavePass")`, llamar a `list_remotes()`, `list("drive:folder")`, `transfer("a", "b", opt, ...)` y `create_remote(...)` → todas las llamadas capturadas contienen exactamente un `--config=C:\mi config\rclone.conf`, y `opts.env_overrides` contiene `RCLONE_CONFIG_PASS = ClavePass`.
    - Con `config_path` vacío y `config_pass` vacío → ninguna llamada contiene `--config` y `env_overrides` no contiene `RCLONE_CONFIG_PASS`.
    - `will_auto_tune`: true para `("gdrive:src", "local:dst", opt)` con `auto_tune=true`; false para `src` no Drive con `auto_tune=true`; false con `opt.extra_flags = "--drive-pacer-min-sleep=50ms"`; false con `set_auto_tune(false)`.
- [ ] **Step 2: Compilar y ver fallo.**
- [ ] **Step 3: Implementar `set_config_path`/`set_config_pass`/`will_auto_tune`/runner mock y `run_cli` privado en `Rclone`**, redirigiendo todas las llamadas `run_process` internas de `rclone.cpp` a `run_cli`. En `scheduler.cpp` tras construir `Rclone rclone` en `run_scheduled_jobs_headless` llamar a `set_config_path(store.settings.rclone_config_path)` y, si `!rclone_config_pass_enc.empty()`, `dpapi_unprotect` → `set_config_pass`. Aplicar también `settings.rclone_config_path` en `Controller::apply_settings`/`start` (Task 11).
- [ ] **Step 4: Ejecutar `RcloneLiteLogicTests.exe` → PASS.**
- [ ] **Step 5: Commit** `feat: propagate rclone.conf profile and config password safely in Rclone CLI`

---

### Task 6: Cliente RC WinHTTP, payload builder y política de backend (`rc`)

**Files:**
- Create: `src/rc.h`, `src/rc.cpp`
- Create: `tests/rc_tests.cpp` (`void run_rc_tests()`)
- Modify: `tests/rclone_integration_tests.cpp` (añadir bloque de prueba RC real contra `rcd` cuando `RCLONE_EXE` está definido — llamando a función helper `run_rc_live_integration(const std::string &rclone_exe)` declarada en `tests/test_assert.h` y definida en un archivo de integración nuevo `tests/rc_live_tests.cpp` enlazado solo a `RcloneLiteRcloneIntegrationTests`, para que los tests unitarios no lancen demonios)
- Modify: `CMakeLists.txt` (`src/rc.cpp` en app y tests; `winhttp` enlazado a ambos; `tests/rc_live_tests.cpp` añadido a `RcloneLiteRcloneIntegrationTests`)

**Interfaces:**
- Produces en `namespace rl`:
  ```cpp
  struct HttpResponse {
      bool ok = false;          // se completó petición HTTP (status puede ser 500)
      int status = 0;           // HTTP status (0 si error de transporte/conexión)
      std::string body;
      std::string error;        // mensaje si !ok
  };
  // path ya es la ruta completa p.ej. "/core/version". basic_user/basic_pass siempre no vacíos en daemon local.
  using HttpTransport = std::function<HttpResponse(const std::string &method, const std::string &url_path,
                                                  const std::string &body_json,
                                                  const std::string &basic_user, const std::string &basic_pass,
                                                  int timeout_ms)>;

  class RcClient {
  public:
      RcClient(std::string base_url, std::string user, std::string pass,
               HttpTransport transport = {}); // transport vacío => WinHTTP real
      void set_base_url(const std::string &url);
      const std::string &base_url() const;
      HttpResponse post(const std::string &endpoint, const nlohmann::json &payload, int timeout_ms = 15000) const;
      bool call_json(const std::string &endpoint, const nlohmann::json &payload, nlohmann::json &out,
                     std::string &err, int timeout_ms = 15000) const;
      // Lanza endpoint con _async y _group y devuelve jobid (>0) o 0 en fallo (error en out_err).
      int64_t start_async_job(const std::string &endpoint, nlohmann::json payload,
                              const std::string &group, std::string &out_err) const;
      // Suma resultados de job/status. done=false mientras !finished.
      struct JobStatus { bool ok = false; bool finished = false; bool success = false; std::string error;
                         nlohmann::json output = nlohmann::json::object(); std::string execute_id; };
      JobStatus job_status(int64_t jobid, std::string *comm_err = nullptr) const;
      OpResult stop_job(int64_t jobid) const;
      std::optional<nlohmann::json> stats_for_group(const std::string &group, std::string *comm_err = nullptr) const;
      static Stats stats_from_rc_json(const nlohmann::json &j); // mapea bytes/totalBytes/speed/eta/transfers/totalTransfers/checks/errors/transferring[] a Stats
      OpResult set_bwlimit_live(const std::string &spec) const; // valida valid_bwlimit(spec) antes de llamar core/bwlimit
  private:
      std::string base_url_, user_, pass_;
      HttpTransport transport_;
  };
  ```
  - Nota conversión URL: `RcClient` recibe `base_url` tipo `"http://127.0.0.1:45678"`. Para WinHTTP implementar `make_winhttp_transport()` usando `WinHttpCrackUrl` sobre `base_url + endpoint` (ruta con query string), `WinHttpConnect`, `WinHttpOpenRequest` con verbo `POST` (o `GET` si endpoint no tiene body — usar siempre `POST` con JSON `{}` porque rclone RC acepta POST en todos los endpoints), `WINHTTP_FLAG_SECURE` solo si scheme es HTTPS, cabecera `Content-Type: application/json` y Basic Auth vía `WinHttpSetCredentials(req, WINHTTP_AUTH_TYPE_BASIC, user, pass, WINHTTP_NO_AUTH_TARGET)` (o header `Authorization: Basic base64(user:pass)` — usar cabecera manual base64, más predecible que negociación NTLM/Basic de WinHTTP), enviar body UTF-8, leer status y cuerpo hasta EOF (cap 64 MB para seguridad), sin seguir redirecciones (`WinHttpSetOption` `WINHTTP_OPTION_DISABLE_REDIRECTS` o simplemente no seguirlas automáticamente — `WinHttpSendRequest` por defecto puede seguir redirecciones salvo deshabilitar: pasar opción `WINHTTP_OPTION_REDIRECT_POLICY` `WINHTTP_OPTION_REDIRECT_POLICY_NEVER` para no reenviar credenciales a otro host).
- `rc_payload_for` y política en `namespace rl`:
  - `std::optional<nlohmann::json> rc_config_for_options(const TransferOptions &opt, std::string &unsupported_reason)`:
    - Devuelve bloque `_config` con `transfers`, `checkers`, `dry_run`, `bwlimit` (si no vacío), `files_from_raw` (si `opt.files_from` no vacío), y booleanos `checksum`, `size_only`, `ignore_existing`, `update` (nota: flag CLI es `--update` o `--update-existing`? En `common_flags` línea 585 se pasa `--update` → en `_config` clave `update` es la opción principal de rclone para `--update`, verificar en integración real; usar `"update": true` cuando `update_existing` y no `ignore_existing`).
    - Devuelve `std::nullopt` con `unsupported_reason` si `opt.mode == "bisync"` o `opt.extra_flags` contiene flags fuera de whitelist mínima o no vacíos → para H1 mantener simple y seguro: cualquier `trim(opt.extra_flags)` no vacío devuelve `nullopt` ("Parámetros adicionales personalizados se ejecutan en modo CLI"). Filtros NO van en `_config`, van en `_filter`.
  - `nlohmann::json rc_filter_block(const std::string &filters)` → `{}` si vacío, o `{ {"filter", array_de_lineas_no_vacias_sin_cr} }`.
  - `enum class ExecBackend { rc_async, cli_child };`
    `struct BackendChoice { ExecBackend backend; std::string reason; };`
    `BackendChoice choose_execution_backend(const TransferOptions &opt, bool rc_ready, bool drive_auto_tune_applies, const std::string &files_from_is_local_temp)` — firma simplificada sin último param innecesario: `BackendChoice choose_execution_backend(const TransferOptions &opt, bool rc_ready, bool drive_auto_tune_applies)`.
    Reglas en orden:
    1. `!rc_ready` → `cli_child` ("Motor en segundo plano no disponible; modo directo").
    2. `opt.dry_run || opt.plan != nullptr` → `cli_child` ("Simulación de seguridad en modo directo").
    3. `opt.mode == "bisync"` → `cli_child` ("Sincronización bidireccional en modo directo").
    4. `drive_auto_tune_applies` → `cli_child` ("Optimización de Google Drive en modo directo").
    5. `!trim(opt.extra_flags).empty()` → `cli_child` ("Flags adicionales en modo directo").
    6. Resto (`mode` copy/sync/move, no dry, plan null, sin extra_flags, sin drive auto_tune) → `rc_async` ("Motor en segundo plano (RC)").
- `Stats stats_from_rc_json`: formato real de `core/stats`: `{"bytes":..., "totalBytes":..., "speed":..., "eta":...(segundos o -1/null), "transfers":..., "totalTransfers":..., "checks":..., "errors":..., "elapsedTime":..., "transferring":[{"name":..., "size":..., "bytes":..., "percentage":..., "speed":..., "speedAvg":...}]}`. Mapear a `Stats` (`active` como `TransferFile` con `name` extraído del último tramo tras `/` si `name` viene como ruta completa o conservar `name`, `size`, `bytes`, `percent`, `speed`).

- [ ] **Step 1: Tests unitarios en `tests/rc_tests.cpp` con `HttpTransport` mock**
  - Mock captura URL completa, método, cabeceras/auth (user/pass pasados a transporte) y JSON recibido.
  - `start_async_job("sync/copy", {{"srcFs","a:"},{"dstFs","b:"}}, "rl/grp1", err)` → payload contiene `"_async": true` y `"_group": "rl/grp1"`; si transport devuelve 200 con `{"jobid": 42, "executeId":"E1"}` devuelve 42.
  - `job_status(42)` parsea `{"finished":true,"error":"","output":{"ok":true},"executeId":"E1","duration":1.5}` → `finished=true`, `success=true`. Si `{"finished":true,"error":"permission denied"}` → `success=false`, `error` contiene `permission denied`. Si status HTTP 500 con body `{"error":"no such job"}` → `job_status` devuelve `ok=false` y error contiene `no such job`.
  - `stats_for_group("rl/grp1")` envía `{"group":"rl/grp1"}` a `/core/stats` y `stats_from_rc_json` convierte correctamente campos (probar `eta: null` → `eta = -1`, y `transferring` array de 2 ficheros rellenando `Stats.active` con `size`, `bytes`, `percent`, `speed`).
  - `set_bwlimit_live("fast")` falla localmente sin llamar a transporte; `set_bwlimit_live("2M")` llama a `/core/bwlimit` con `{"rate":"2M"}` (verificar clave real de `core/bwlimit` en doc oficial RC: en `rc.md` `core/bwlimit` toma parámetro `rate` — confirmarlo con `webfetch` del ancla `core-bwlimit` en el fichero guardado antes de escribir test, y fijar la clave exacta).
  - Tests de `choose_execution_backend` para las 6 ramas en orden y `rc_config_for_options` (`update_existing` vs `ignore_existing`, `files_from_raw` con contenido multilínea, rechazo de `extra_flags` `"--ignore-checksum"`).
- [ ] **Step 2: Compilar y ver fallo.**
- [ ] **Step 3: Implementar `src/rc.h` y `src/rc.cpp`.**
- [ ] **Step 4: Test de integración RC real (`tests/rc_live_tests.cpp`) con `rclone.exe` real:** (se ejecutará en Task 7 junto con `RcdDaemon`, o arrancar `rclone rcd` manualmente en el test con `run_process` en thread y handle para probar `RcClient` directamente)
  - Arranca `rclone rcd --rc-addr=127.0.0.1:<puerto_libre> --rc-user=u_test --rc-pass=p_test_secreto --rc-job-expire-duration=1h` en un thread con `ProcessHandle`.
  - Espera a que `core/version` responda ok (hasta 10 s).
  - Crea carpetas locales temporales `src` (con `a.txt`, `b.txt`, `notas.tmp`) y `dst`.
  - Llama `sync/copy` vía `start_async_job` con `rc_config_for_options` (filtro `"- *.tmp\n"` en `_filter`) → `jobid > 0`; espera a `job_status` `finished` (timeout 20 s) → `success == true`; verifica en disco que `a.txt` y `b.txt` existen en `dst` y `notas.tmp` NO.
  - Segunda pasada con `start_async_job` y cancelación temprana: probar `job/stop` sobre un job iniciado (si termina antes de poder pararlo por ser local instantáneo, aceptar `job_status.finished` o `stop_job` ok — no flaky). En cambio probar `stats_for_group` y `set_bwlimit_live("1M")` → `core/bwlimit` devuelve `{"rate": ...}` sin error y restaurar `{"rate":""}`.
  - Verifica que llamar `POST` sin credenciales devuelve HTTP 401 (seguridad de `rcd` con auth activa).
  - Mata `rcd` con `handle.kill()` al acabar y espera al thread.
  - Se integra en `rclone_integration_tests.cpp` (solo se ejecuta cuando `RCLONE_EXE` está definido — en CI y en nuestra ejecución local definimos `RCLONE_EXE`).
- [ ] **Step 5: Compilar y ejecutar `ctest --test-dir build --output-on-failure` con `RCLONE_EXE` apuntando al `rclone.exe` portable → PASS (incluye integración RC real).**
- [ ] **Step 6: Commit** `feat: add rclone Remote Control HTTP client and execution policy`

---

### Task 7: `RcdDaemon` gestionado con ciclo de vida y respaldo (`daemon`)

**Files:**
- Create: `src/daemon.h`, `src/daemon.cpp`
- Create: `tests/daemon_tests.cpp` (lógica pura de estado/selección de puerto/argumentos y ciclo con proceso mock inyectado)
- Modify: `tests/rc_live_tests.cpp` (añadir test de `RcdDaemon` real arrancando con `rclone.exe` portable, consultando `core/version`, matando a mano el proceso y comprobando reconexión automática o estado limpio)
- Modify: `tests/logic_tests.cpp`, `CMakeLists.txt`

**Interfaces:**
- Produces en `namespace rl`:
  ```cpp
  enum class DaemonState { stopped, starting, ready, unavailable };
  struct DaemonLaunchSpec {
      std::string exe;
      int port = 0;
      std::string user;
      std::string pass;
      std::string config_path;
  };
  std::vector<std::string> build_rcd_args(const DaemonLaunchSpec &spec); // siempre rcd, --rc-addr=127.0.0.1:<port>, --rc-user=, --rc-pass=, --rc-job-expire-duration=1h, y --config=<path> si no vacío
  int find_free_loopback_port(); // bind temporal a 127.0.0.1:0 devuelve puerto asignado por Windows (WSAStartup ya inicializado o llamarlo con refcount), evita carrera casi nula al reintentar

  class RcdDaemon {
  public:
      // client_out recibe un RcClient listo; el daemon posee y protege credenciales internamente.
      RcdDaemon() = default;
      ~RcdDaemon(); // stop() y espera fin del thread supervisor (máx. 5 s; mata proceso antes)
      // Lanza en segundo plano (no bloquea UI). Usa RunProcessOptions.env_overrides para RCLONE_CONFIG_PASS si config_pass no vacío.
      void start(const std::string &rclone_exe, const std::string &config_path,
                 const std::string &config_pass = "");
      void stop(); // pide parada, mata proceso hijo y hace join del supervisor con timeout razonable
      DaemonState state() const;
      // Devuelve true si state()==ready. `client` queda copiado para usar en el hilo llamador.
      bool get_client(RcClient &client) const;
      std::string status_text() const; // p.ej. "Motor RC activo en 127.0.0.1:51234" / "Motor RC no disponible (modo CLI)"
      // Para tests inyectables: lanzador de proceso bloqueante tipo run_process; por defecto run_process.
      using LongProcessRunner = std::function<ProcessResult(const std::string &, const std::vector<std::string> &,
                                                           ProcessHandle *, const RunProcessOptions &)>;
      void set_process_runner_for_tests(LongProcessRunner fn, HttpTransport probe_transport);
  };
  ```
  - Implementación: hilo supervisor único controlado por `std::atomic<bool> stop_{false}` y `std::mutex mu_` que protege `state_`, `port_`, `user_`, `pass_`, `client_` y `std::shared_ptr<ProcessHandle> current_handle_`. En cada iteración mientras `!stop_`: elige puerto y credenciales con `random_hex`, crea `ProcessHandle` compartido, lanza hilo hijo que llama `runner(exe, build_rcd_args(spec), handle, run_opts)` (guardando `ProcessResult` y señalando condvar de terminación del hijo), en paralelo el supervisor sondea `core/version` cada 250 ms (máx. 15 s) usando `client_.post("/core/version", {}, 2000)`; si `ready`, espera a que termine el proceso hijo (condvar wait); cuando termina (crash o kill externo) y `!stop_`, incrementa backoff (1s, 2s, 4s, 8s, 16s máx 30s — sin límite de 5 intentos permanentes o hasta 10 intentos con reset del contador tras haber estado `ready` > 30 s, de modo que un daemon que funcionó bien y murió se recupera siempre, y uno que no arranca nunca acaba en `unavailable` tras 5 fallos consecutivos). Al salir de `stop()` pone `stop_=true` y llama a `handle->kill()` fuera del lock si lo hubiera, y hace join del supervisor (el proceso muere con `kill()`, el thread lanzador termina; si un runner mock no responde a kill en 5 s el `stop()` no se cuelga: separa threads con `join` solo tras `kill` y espera con `std::future`/condvar hasta 5 s). En tests usar un `LongProcessRunner` fake que duerme en bucle de 50 ms hasta `handle->killed()` y devuelve — así `stop()` termina en < 1 s de forma determinista.

- [ ] **Step 1: Tests unitarios con mocks en `tests/daemon_tests.cpp`**
  - `build_rcd_args` incluye siempre `--rc-addr=127.0.0.1:<port>` (nunca `0.0.0.0`), `--rc-user=`, `--rc-pass=`, `--rc-job-expire-duration=1h`, NO contiene `--rc-no-auth`, y añade `--config=...` cuando `config_path` no está vacío.
  - Con `LongProcessRunner` fake (simula que el proceso “no arranca” devolviendo exit_code 1 inmediatamente) + `HttpTransport` mock que devuelve error de conexión → `start(...)` acaba en `state() == DaemonState::unavailable` (tras los 5 reintentos rápidos con runner que falla instantáneo; inyectar backoff escalado en tests mediante parámetro o multiplicador `backoff_scale` de test) y `get_client` devuelve false. `stop()` retorna en < 2 s.
  - Con runner fake que se mantiene vivo hasta `handle->killed()` y `HttpTransport` mock que responde 200 `{"version":"v1.76.0"}` a `/core/version` → tras `start`, `state()` alcanza `ready` en < 2 s y `get_client` devuelve un `RcClient` cuyo `post("/core/version", ...)` usa el `user`/`pass` esperados del spec generado. Llamar a `stop()` → `state() == stopped` y el proceso fake recibió `kill()`.
- [ ] **Step 2: Compilar y ver fallo.**
- [ ] **Step 3: Implementar `src/daemon.h` y `src/daemon.cpp`.**
- [ ] **Step 4: Añadir en `tests/rc_live_tests.cpp` prueba con `RcdDaemon` real (runner por defecto `run_process` y transporte WinHTTP real)**:
  - `daemon.start(rclone_exe, "", "")`; espera `ready` (hasta 15 s); `daemon.get_client(client)` → `client.post("/core/version", {})` ok; `daemon.status_text()` contiene `127.0.0.1`.
  - `daemon.stop()` → `state() == stopped` en < 5 s. Esto prueba de verdad la interacción `run_process` + `ProcessHandle::kill()` + WinHTTP.
- [ ] **Step 5: Ejecutar `ctest --test-dir build --output-on-failure` con `RCLONE_EXE` definido → PASS.**
- [ ] **Step 6: Commit** `feat: add supervised local rclone rcd daemon lifecycle`

---

### Task 8: `QueueScheduler` puro (concurrencia, prioridades y colisión de destinos) (`queue`)

**Files:**
- Create: `src/queue.h`, `src/queue.cpp`
- Create: `tests/queue_tests.cpp` (`void run_queue_tests()`)
- Modify: `tests/logic_tests.cpp`, `CMakeLists.txt`

**Interfaces:**
- Produces en `namespace rl`:
  ```cpp
  struct QueueEntry {
      std::string id;           // id del Task
      int priority = 1;         // 3=manual, 2=job programado, 1=watcher/baja, 0=preview (preview prefiere 3? usar 2 manual? Definir constantes abajo)
      std::string conflict_key; // ruta remota/local de destino normalizada, vacío = sin conflicto
      uint64_t seq = 0;         // orden de llegada (FIFO dentro de misma prioridad)
  };
  constexpr int kPrioMaintenance = 1;
  constexpr int kPrioScheduled = 2;
  constexpr int kPrioManual = 3;

  struct RunningEntry {
      std::string id;
      std::string conflict_key;
  };

  class QueueScheduler {
  public:
      void enqueue(QueueEntry e); // sustituye si el mismo id ya existe (no duplica)
      bool remove(const std::string &id);
      void clear();
      void set_paused(bool p);
      bool paused() const;
      size_t size() const;
      void set_running(std::vector<RunningEntry> r);
      // Devuelve hasta `max_running` candidatos que no superen capacidad (count(running_) + out.size() < max_running),
      // ordenados por prioridad descendente y seq ascendente, y que no compartan conflict_key con running_ ni entre ellos.
      // No elimina de la cola: la extracción efectiva la hace Controller con pop_next_selected(ids).
      std::vector<std::string> select_dispatchable(int max_running) const;
      std::vector<std::string> pending_ids() const; // en el orden de prioridad actual
      static std::string conflict_key_for(const std::string &dst); // minúsculas si local (letra unidad), barras '/' normalizadas, sin barra final
  private:
      std::vector<QueueEntry> items_;
      std::vector<RunningEntry> running_;
      bool paused_ = false;
      uint64_t next_seq_ = 1;
  };
  ```
- Notas de regla: si `paused_` es true, `select_dispatchable` devuelve `{}` (las tareas en ejecución NO se detienen). `conflict_key_for("gdrive:Foo/Bar/")` → `"gdrive:foo/bar"` para comparación uniforme sin case (basta lower-case para conflict_key porque un falso negativo de conservadurismo solo retrasa una tarea y nunca corrompe — documentarlo). Para `conflict_key` dos destinos anidados (`drive:a` y `drive:a/sub`) también deben considerarse en conflicto (helper `conflicts(a_key, b_key)` que además devuelve true si uno es prefijo del otro terminado en `/` o `:`, evitando dos `sync` en la misma rama).

- [ ] **Step 1: Tests unitarios en `tests/queue_tests.cpp`**
  - Capacidad: con `max_running=2` y 4 encolados devuelve exactamente los 2 primeros.
  - Prioridad: con prioridad 1 llegado antes y prioridad 3 llegado después → `select_dispatchable(1)` elige el de prioridad 3; empate de prioridad respeta FIFO por `seq`.
  - Pausa: `set_paused(true)` → `select_dispatchable(5)` vacío, pero `size()` conserva los encolados; al `set_paused(false)` vuelven a salir.
  - Conflictos: `running_` tiene `conflict_key = "gdrive:docs"` y encolados `"gdrive:docs/sub"`, `"gdrive:other"`, `"local:c:/x"` → selecciona solo `"gdrive:other"` y `"local:c:/x"` (sin colisión); y dos encolados que chocan entre sí (`"drive:a"` y `"drive:a/b"`) → solo sale el primero en esa tanda.
  - Eliminación y deduplicación: `remove("id2")` lo saca; encolar mismo `id` dos veces no lo duplica en `pending_ids()`.
  - `conflict_key_for` normaliza `"C:\\Users\\A\\"` y `"gdrive:Fotos/"` de forma estable.
- [ ] **Step 2: Compilar y ver fallo.**
- [ ] **Step 3: Implementar `src/queue.h` y `src/queue.cpp`.**
- [ ] **Step 4: Ejecutar `RcloneLiteLogicTests.exe` → PASS.**
- [ ] **Step 5: Commit** `feat: add pure priority and collision-aware queue scheduler`

---

### Task 9: Config encryption real y modo helper `--config-pass-helper`

**Files:**
- Create: `src/config_crypto.h`, `src/config_crypto.cpp` (lógica pura + ejecutor Win32 real de `config encryption`)
- Create: `tests/config_crypto_tests.cpp` (`void run_config_crypto_tests()`)
- Modify: `src/main.cpp` (procesar `--config-pass-helper` antes de `signal_existing_instance()` y antes de Slint)
- Modify: `src/rclone.h` / `src/rclone.cpp` (método `OpResult change_config_encryption(const std::string &mode, const std::string &old_pass, const std::string &new_pass) const` — implementado llamando a `run_config_encryption(*this, mode, old_pass, new_pass)` o directamente en `config_crypto` usando `rclone.executable()` y `rclone.config_path()`)
- Modify: `tests/logic_tests.cpp`, `CMakeLists.txt` (`src/config_crypto.cpp` en ambos targets)

**Interfaces:**
- Produces en `namespace rl`:
  - `struct ConfigPassPlan { bool already_encrypted = false; int expected_calls = 1; std::string plain_for_call(int one_based_call, const std::string &old_pass, const std::string &new_pass) const; };`
    - Si `already_encrypted == false` y `mode == "set"`: llamada 1 devuelve `new_pass`.
    - Si `already_encrypted == true` y `mode == "set"` (cambio): llamada 1 devuelve `old_pass`, llamada 2 devuelve `new_pass`.
    - Si `mode == "remove"`: llamada 1 devuelve `old_pass` (`expected_calls = 1`).
  - `std::optional<std::wstring> make_owner_only_dacl_wsidacl()` o función `bool write_owner_only_file(const std::string &path, const std::string &content)` (crea archivo con `CreateFileW` pasando `SECURITY_ATTRIBUTES` con DACL que solo contiene un ACE para el SID del token de proceso actual — obtener SID con `OpenProcessToken`/`GetTokenInformation(TokenUser)` y `SetEntriesInAclW`/`InitializeAcl` o string SDDL simplificado `D:P(A;;GA;;;<SID>)` con `ConvertStringSecurityDescriptorToSecurityDescriptorW` pasado como `lpSecurityDescriptor` en `SECURITY_ATTRIBUTES` — más simple y fiable que construir ACL manualmente).
  - `int run_config_pass_helper_main()`: lee variable de entorno `RCLONE_LITE_PWSTATE_FILE` de su propio proceso (la inyecta la app en `env_overrides` privados para `rclone config encryption` — el archivo de estado contiene `{old_dpapi, new_dpapi, already_encrypted, mode, counter}` protegido además por mutex con nombre derivado del nombre de archivo; lee JSON, calcula `plain_for_call(counter+1, dpapi_unprotect(old_dpapi), dpapi_unprotect(new_dpapi))`, incrementa `counter` y guarda el JSON, imprime la contraseña en `std::cout` con salto de línea y devuelve 0; si algo falla escribe error a `std::cerr` y devuelve 1 — nunca imprime contraseña en stderr).
  - `OpResult run_config_encryption(const Rclone &rc, const std::string &mode, const std::string &old_pass, const std::string &new_pass, ProcessRunnerFn runner = {})`:
    - Valida `mode` ∈ `{"set", "remove"}` y `new_pass` no vacía si `mode=="set"`; `old_pass` obligatoria si `mode=="remove"`.
    - Ejecuta primero `rclone config encryption check` con `old_pass` (si cifrado) vía `run_cli` con `--password-command`? Mejor usar `RCLONE_CONFIG_PASS` env override para el `check` previo (`Rclone` ya soporta `set_config_pass` — copiar `Rclone probe = rc; probe.set_config_pass(old_pass);` y llamar comando `config encryption check`; devuelve exit_code 0 si contraseña correcta/descifrable y distinto de 0 si falla → si `old_pass` está mal no se lanza el `set` destructivo). Para saber `already_encrypted`, ejecutar `config encryption check` **sin** `RCLONE_CONFIG_PASS`: si config no cifrado devuelve 0 con mensaje de que no está cifrado, y si está cifrado sin contraseña falla. Verificar comportamiento exacto con `rclone.exe` real en test de integración local (puedo añadir test en `tests/rc_live_tests.cpp` o un test de `config encryption` usando el `rclone.exe` portable — `config encryption set` crea un `rclone.conf` temporal pasado con `--config` apuntando a un fichero temporal del test con `[dummy]\ntype = local\n` → así se prueba contra rclone real el helper `--password-command` sin tocar el config real del usuario!). Esto es muy valioso: probar helper real con rclone real y archivo config temporal garantiza que el protocolo de `--password-command` funciona de verdad.
    - Construye `helper_args`: `--password-command="<current_exe>" --config-pass-helper` (como un solo argumento string; rclone lo parsea con split de comandos → comillas dobles escapadas correctamente alrededor de `current_executable_path()`). Pasar `--config` del `rc.config_path()` y `RunProcessOptions.env_overrides` con `RCLONE_LITE_PWSTATE_FILE = <ruta_temp_estado>` y sin `RCLONE_CONFIG_PASS` en ese proceso (asegurar que el env block no hereda `RCLONE_CONFIG_PASS` del padre si estuviera — nuestra app nunca la pone en su propio entorno, solo en `env_overrides` de hijos, así que seguro).
    - Borra el archivo de estado en RAII (`TempFileGuard`) al terminar siempre, y `std::remove` adicional del mutex file (no hay archivo de mutex, usa named mutex).

- [ ] **Step 1: Tests unitarios en `tests/config_crypto_tests.cpp`**
  - `ConfigPassPlan` para los 3 escenarios (`sin cifrar → set` 1 llamada devuelve nueva; `ya cifrado → set` 2 llamadas primera antigua segunda nueva; `remove` 1 llamada antigua).
  - `write_owner_only_file` en `%TEMP%`: escribe contenido UTF-8 y un `std::ifstream` normal de este usuario lo lee igual; verificar con `GetSecurityInfo` o `GetNamedSecurityInfoW` que la DACL tiene exactamente 1 ACE y no incluye `Everyone` (`S-1-1-0`) ni `Authenticated Users` (`S-1-5-11`).
  - Test de `run_config_pass_helper_main()` invocado como subproceso real del exe? En tests el exe es `RcloneLiteLogicTests.exe`, no `RcloneLite.exe` — el helper está en `RcloneLite.exe` (`src/main.cpp`), así que probarlo E2E como test manual en local tras compilar la app (`RcloneLite.exe` con config temporal cifrándolo con `run_config_encryption` desde un pequeño llamador en `rc_live_tests.cpp` usando `current_executable_path()` no sirve en test exe porque `RcloneLiteLogicTests.exe` no tiene `main` helper). Solución limpia: añadir en `src/main.cpp` el handler `--config-pass-helper`, y en `run_config_encryption` pasar explícitamente `helper_exe_path` como parámetro opcional (por defecto `""` → usa `GetModuleFileNameW` del proceso actual; en producción es `RcloneLite.exe`, y en un test de integración específico ejecutado desde `RcloneLite.exe` o mediante ruta inyectada apuntando a `build\RcloneLite.exe` se prueba el helper real). Para automatizarlo en `ctest` sin Slint GUI en test exe, escribir un pequeño target? Más simple: probar `run_config_pass_helper_main()` directamente llamándola en el proceso de tests (modifica env del proceso solo dentro del test con `_putenv_s` restaurando después y redirige `std::cout` a `std::stringstream` temporal con `std::cin` no tocado) → testea toda la lógica del helper sobre disco + DPAPI + mutex, y en local tras compilar `RcloneLite.exe` hacer un comando PowerShell manual real de `config encryption` sobre un `.conf` temporal para verificar la integración end-to-end de flags con rclone 1.76.0. Añadir también verificación en CI (puede añadirse al `.github/workflows`? No hace falta tocar CI si el test unitario cubre el contrato y el comando local real pasa; incluso podemos añadir una prueba en `rc_live_tests.cpp` si compilamos `config_crypto` con `helper_exe_override` — basta llamar a `run_config_encryption` con un helper script `.cmd` temporal de test que imite las llamadas? No: en local haremos la prueba E2E real manual de `RcloneLite.exe --config-pass-helper` y documentaremos el resultado).
- [ ] **Step 2: Compilar y ver fallo.**
- [ ] **Step 3: Implementar `src/config_crypto.h/.cpp`, hook en `src/main.cpp` (`if (strcmp(argv[i], "--config-pass-helper")==0) return rl::run_config_pass_helper_main();` antes de todo) y método `Rclone::change_config_encryption` delegando a `run_config_encryption`.**
- [ ] **Step 4: Ejecutar `RcloneLiteLogicTests.exe` → PASS.**
- [ ] **Step 5: Commit** `feat: add safe rclone.conf encryption with DPAPI-backed password helper`

---

### Task 10: Integrar cola paralela y motor RC en `Controller`, scheduler y panel de transferencias

**Files:**
- Modify: `src/controller.cpp` (integración de `QueueScheduler`, `RcdDaemon`, `NamedMutexLock` slots/jobRun, tareas RC async + CLI)
- Modify: `src/scheduler.cpp` (`run_due_jobs_unlocked` adquiere `JobRun` mutex por job y `acquire_transfer_slot` por job; pasa `rclone_config_path` al `Rclone`)
- Modify: `src/rclone.h` (declarar un punto de entrada para ejecutar un Step/transferencia vía RC o función en `controller.cpp` que encapsule `run_transfer_via_rc`)
- Modify: `ui/types.slint` (`TransferRow` añade `queued: bool` al final — Slint struct añadir campo requiere que todo literal en C++ use campos con nombre: `TransferRow r;` usa asignación campo a campo en C++ (ya lo hace `r.id = ...`), y en `.slint` solo lee → añadir al final es compatible; comprobar con grep si hay literales `TransferRow {...}` en `.slint`)
- Modify: `ui/backend.slint` (propiedades `queue-paused: bool`, `motor-status: string`, `rc-bwlimit-input: string`, callbacks `toggle-queue-pause()`, `apply-rc-bwlimit()`)
- Modify: `ui/transfers.slint` (botón Pausar/Reanudar cola, etiqueta de estado en filas `state == "queued"`, badge/etiqueta de motor y campo límite de velocidad en vivo opcional)
- Modify: `src/CMakeLists`? (ya cubierto arriba)
- Verificación: compilar `RcloneLite.exe` y `RcloneLiteLogicTests`, ejecutar `ctest` completo con `RCLONE_EXE`.

**Interfaces / comportamiento exacto en `Controller`:**
- Nuevos miembros en `Controller`:
  - `QueueScheduler queue_sched_;`
  - `bool queue_paused_ = false;`
  - `RcdDaemon daemon_;`
  - `std::map<std::string, std::shared_ptr<NamedMutexLock>> task_slot_leases_;` (guardado bajo mutex o solo tocado desde hilo UI vía `post`; el worker thread NO accede directamente a miembros de UI — mantener disciplina: el hilo de trabajo adquiere `auto lease = acquire_transfer_slot(...)` localmente y `post(...)` registra/release en UI solo al terminar la tarea; mientras tanto `lease` vive en el stack del worker thread → RAII perfecto y sin data races).
  - `std::map<std::string, std::atomic<int64_t>> task_rc_jobids_;` o más limpio: `std::shared_ptr<std::atomic<int64_t>> rc_jobid` creado dentro del scope del Task y guardado en un struct `TaskRuntime { std::shared_ptr<ProcessHandle> handle; std::shared_ptr<std::atomic<int64_t>> rc_jobid; std::atomic<bool> cancel_requested{false}; }` almacenado en `std::map<std::string, std::shared_ptr<TaskRuntime>> active_rt_` (accedido bajo `std::mutex tasks_mu_` solo para cancelar desde UI; `cancel_task` desde UI pone `cancel_requested=true`, llama `t->handle.kill()` y si `rc_jobid->load() > 0` lanza `spawn` que crea `RcClient` y llama `stop_job(jobid)` — nunca llamada HTTP bloqueante en el hilo UI).
- Cola unificada:
  - Mantener `pending_` como `std::vector<PendingTask>` (en vez de `std::deque` para poder ordenar/reordenar) junto a `QueueScheduler queue_sched_` sincronizado. `priority` al crear `Task` se calcula con función pura en `queue.h` `priority_for_trigger(trigger, mode)`: `"manual"`/`"preview"` → `kPrioManual` (3); `"scheduled"` → `kPrioScheduled` (2); resto → 2. En `start_task`:
    - `t->queued = true`, se añade a `tasks_` y a `pending_` y `queue_sched_.enqueue({t->id, prio, conflict_key_para_task(steps), next_seq})`.
    - Llamar a `pump_queue()` que calcula `auto ids = queue_sched_.select_dispatchable(store_.settings.max_parallel_jobs)` y lanza **todos** los `PendingTask` cuyo `id` esté en `ids` llamando a `launch_task` para cada uno (cada `launch_task` incrementa `running_tasks_count_`, y su callback final en `post` decrementa y vuelve a llamar a `pump_queue()`). **Ya no hay `bool task_running_` global único**; sustituir usos restantes (buscar todas las apariciones de `task_running_` en `controller.cpp` antes de editar) por `running_tasks_count_ > 0` donde signifique “hay algo corriendo” (p. ej. bloqueos de cambio de perfil o cierre) y por tamaño de pendientes para UI.
    - `conflict_key` de un Task con varios Steps: la primera ruta `dst` no vacía normalizada (`QueueScheduler::conflict_key_for(s.dst)`); para evitar que dos tareas del mismo job choquen además guardamos `running_jobs_` existente (ya evita doble ejecución manual del mismo `Job` en GUI). Además `conflict_key_for` comparado con solapamiento de prefijo en `QueueScheduler` (del Task 8).
    - Al cancelar tarea encolada `cancel_task` ya existente la saca de `pending_` y llama `finish_task` + `pump_queue()` (asegurar también `queue_sched_.remove(t->id)`).
    - `toggle_queue_pause()` invierte `queue_paused_`, llama `queue_sched_.set_paused(queue_paused_)`, actualiza `detail` de filas en cola a `"Cola en pausa"` y llama `refresh_active()` y `B().set_queue_paused(queue_paused_)` (y si se reanuda llama `pump_queue()`).
- Ejecución por tarea en `launch_task`:
  - Worker thread adquiere primero `SlotLease`: `acquire_transfer_slot(max_parallel_clamped, 3600*1000, &cancel_flag)` (con cancelación cuando `t->handle.killed()`). Si no se consigue (cancelado) → terminar limpio. Así aunque `max_parallel_jobs` se baje en caliente, los que ya corren terminan y no entran nuevos por encima de los slots compartidos.
  - Para Jobs (`!t->job_id.empty()`): adquirir además `NamedMutexLock::acquire(job_run_mutex_name(t->job_id), 0)`; si ya está ocupado por otro proceso, esperar con bucle hasta `lock_wait` (p. ej. 600 s) comprobando cancelación, para no correr el mismo job dos veces.
  - Por cada Step (secuencial, igual que hoy):
    - Decidir backend: `bool drive_tune = rc_.will_auto_tune(s.src, s.dst, s.opt); RcClient rc_client(...); bool have_rc_client = daemon_.get_client(rc_client); auto choice = choose_execution_backend(s.opt, have_rc_client && store_.settings.use_rc_daemon, drive_tune);` (ojo: leer `store_.settings` desde worker thread mientras GUI la modifica es data race → capturar `const bool use_rc_setting` en snapshot al lanzar el Task en el hilo UI).
    - Si `choice.backend == cli_child`: código actual de `rc_.transfer` / `rc_.transfer_file` (sin `lock_wait_seconds` mutex ya eliminado), actualizando `on_stats` idéntico a hoy.
    - Si `choice.backend == rc_async`:
      - Construye payload `{{"srcFs", s.src}, {"dstFs", s.dst}}`, merge con `*rc_config_for_options(s.opt, why)` (campos `_config`? Decisión consistente: `rc_payload_for` de Task 6 debe devolver el payload COMPLETO con `_config` y `_filter` ya anidados para `sync/copy`/`sync/sync`/`sync/move`/`operations/copyfile` según `s.file`: para ficheros simples `s.file` (`copyto`/`moveto`) es más fácil usar CLI (`transfer_file`) o mapear `operations/copyfile` con `srcFs, dstFs` — `copyto` especifica directorio destino + nombre; para evitar errores de semántica de nombre en `operations/copyfile` enviamos `s.file == true` a `cli_child` también en `choose_execution_backend` y documentamos: RC asíncrono en Hito 1 se usa para directorios (`copy`/`sync`/`move` entre carpetas), ficheros sueltos van por CLI rápido con su progreso ya excelente. Añadir regla en Task 6: `if (file_op)` → `cli_child`. Pasar `s.file` a `choose_execution_backend` o marcarlo antes; definimos firma `choose_execution_backend(const TransferOptions &opt, bool rc_ready, bool drive_auto_tune_applies, bool single_file = false)`).
      - Endpoint según modo: `"sync/copy"`, `"sync/sync"`, `"sync/move"`.
      - `int64_t jobid = rc_client.start_async_job(endpoint, payload, "rl/" + t->id, err)`; si `jobid <= 0` → **fallback a CLI para este Step** (`rc_.transfer`) registrando en log `info` que se usa modo directo (seguro porque el job async falló en el arranque con `jobid==0` o `start_async_job` no arrancó nada — si la respuesta fue ambigua por timeout justo tras enviar, evitar doble copia: `start_async_job` devuelve 0 solo en fallo HTTP status != 200 o JSON sin `jobid`; en error de transporte/timeout en la petición inicial se devuelve un código distinto o `start_async_job` devuelve `std::optional<int64_t>` y un flag `may_be_running`: para seguridad, en error de transporte ambiguo NO hacer fallback automático a CLI sino devolver error claro y ofrecer Reintentar, para no lanzar dos copias simultáneas del mismo directorio. En tests documentar).
      - Si `jobid > 0`: guardar `rc_jobid->store(jobid)`. Bucle cada 1 s mientras `!finished`: consultar `job_status(jobid)` y `stats_for_group("rl/" + t->id)`; convertir `Stats` y llamar al mismo lambda `on_stats` de siempre. Si `t->handle.killed()` (cancelado desde UI): llamar `rc_client.stop_job(jobid)`, esperar confirmación o terminar como cancelado. Si `!comm_err.empty()` en 3 polls seguidos o cambió `executeId` respecto al inicial → fallar Step con `"El motor en segundo plano se detuvo durante la transferencia."`. Cuando `finished`: si `success` continuar Step siguiente; si `!success` y no cancelado → `failures.push_back(r.message)`.
- UI de transferencias:
  - En `refresh_active()` (líneas ~1146) asegurarse de poblar los campos `TransferRow` existentes (ya lo hace; ver qué pone para `t->queued` y ajustar `detail` a `"En cola: esperando turno…"` o `"Cola en pausa"` cuando `t->queued`).
  - En `transfers.slint`:
    - Botón en cabecera junto a “Cancelar todo”: `text: Backend.queue-paused ? "Reanudar cola" : "Pausar cola"; visible: Backend.active-transfers.length > 0` → `clicked => { Backend.toggle-queue-pause(); }`.
    - En la fila: el icono/cruz de cancelar existe; añadir antes del `ProgressBar` (o sustituir visualmente por barra atenuada) cuando `t.state == "queued"` mostrar `Text` pequeño con `t.detail` (ya se muestra abajo) y ocultar `ProgressBar` animado o dejarlo con valor 0 y color `Theme.text-faint` (si `ProgressBar` tiene prop `tone` solo acepta color — pasar `t.state == "queued" ? Theme.border : ...`).
    - En la cabecera o bajo barra superior mostrar `Text { text: Backend.motor-status; font-size: 11px; color: Theme.text-faint; }` y un mini grupo en la tarjeta derecha (`SpeedChart` debajo) con `TextField` para límite en vivo + `Btn` "Aplicar" → `Backend.apply-rc-bwlimit()` que valida `valid_bwlimit` y llama `rc_client.set_bwlimit_live` en `spawn` mostrando toast de confirmación o error.
- En `scheduler.cpp` `run_due_jobs_unlocked` (líneas 86–160):
  - Adquirir `auto job_lock = NamedMutexLock::acquire(job_run_mutex_name(job.id), 0);` — si no se obtiene (job ya corriendo en GUI), saltar ese job en este tick sin marcarlo como error (actualizar? no tocar `last_run` para que no se marque como ejecutado si no corrió — comprobar qué hace hoy líneas 99-110 y mantener comportamiento coherente: simplemente `continue`).
  - Adquirir `auto slot = acquire_transfer_slot(store.settings.max_parallel_jobs, 600*1000, nullptr)` alrededor de la ejecución de cada job (liberado al acabar el job). Mantener `lock_wait_seconds` inofensivo.
  - Aplicar `rclone.set_config_path`/`set_config_pass` también cuando `Rclone` ya se creó fuera — el `rclone` que entra en `run_due_jobs` viene configurado desde `run_scheduled_jobs_headless` y desde `Controller` (`rc_` tendrá su `config_path` sincronizado en `apply_settings`).

- [ ] **Step 1: Actualizar tests unitarios afectados por `choose_execution_backend` con `single_file` y ejecutar suite unitaria para validar el motor subyacente.**
- [ ] **Step 2: Editar `Controller` (`controller.cpp`), `scheduler.cpp`, `types.slint`, `backend.slint` y `transfers.slint`.**
  - Buscar primero todas las referencias a `task_running_` y `start_next_task()` con `grep` para reemplazar todas consistentemente sin dejar variables huérfanas.
  - Inicializar `daemon_` al arrancar (`start()`): si `store_.settings.use_rc_daemon` llamar `daemon_.start(effective_exe_path(), store_.settings.rclone_config_path, config_pass_claro_en_memoria)`; hacer `refresh_motor_status()` con un timer ya existente de `start()` (hay timer de 1s para retry requests/background/mounts — añadir refresco de `motor-status` allí o en `refresh_active`).
  - En `shutdown()`: llamar `daemon_.stop()` después de cancelar tareas (o cancelar tareas RC primero con `job/stop` y parar `daemon_`); comprobar `close_policy.h` / `should_warn_before_exit` sigue usando `tasks_.size()` que incluye tareas en cola (bien: no cerrar sin avisar si hay cola pendiente).
- [ ] **Step 3: Reconfigurar CMake y compilar app + tests localmente (`cmd /c build.bat` con cargo en PATH, tras `cmake -S . -B build`).**
- [ ] **Step 4: Ejecutar `ctest --test-dir build --output-on-failure` con `RCLONE_EXE` → todos PASS.** Verificar manualmente con PowerShell levantando dos tareas locales en paralelo mediante un pequeño test o log en la app? Los tests de `QueueScheduler` + slots cubren la concurrencia; además probar manualmente ejecutando `RcloneLite.exe` una vez con datos aislados en `%APPDATA%` temporal de prueba para verificar que abre sin crash y muestra panel de cola nuevo (lanzar proceso, esperar 8 s, cerrar proceso y comprobar `errors.log` sin excepciones).
- [ ] **Step 5: Commit** `feat: run tasks concurrently with unified queue and live RC engine`

---

### Task 11: Ajustes de motor en UI: concurrencia, descarga verificada de `rclone.exe`, perfil `rclone.conf` y cifrado

**Files:**
- Create: `src/rclone_manager.h`, `src/rclone_manager.cpp` (lógica de rutas de gestión de binario + parseo SHA256SUMS + descarga verificada; enlazado solo al target `RcloneLite` salvo funciones puras de parseo/precedencia que también van a tests — separar funciones puras en `rclone_manager.cpp` sin WinHTTP para poder enlazarlo a tests y que la descarga WinHTTP se haga en función separada en `rclone_manager_dl.cpp` solo app, o reutilizar transporte WinHTTP de `rc`? `rclone.exe` y `SHA256SUMS` vienen de `https://downloads.rclone.org/...` (no GitHub): el `http_get` interno de `updater.cpp` es anónimo y limita redirects/prefijos. Implementar descargador HTTPS GET sencillo en `rclone_manager.cpp` con WinHTTP igual que en `updater.cpp`, enlazado a ambos targets ya que tests solo llaman a funciones puras y no llaman a red. Enlazar `winhttp` ya está previsto).
- Modify: `tests/rclone_config_tests.cpp` (añadir tests de `parse_sha256sums` y `choose_rclone_executable`)
- Modify: `ui/backend.slint` (nuevas props/callbacks abajo)
- Modify: `ui/pages.slint` (tarjetas en SettingsPage)
- Modify: `src/controller.cpp` (`effective_exe_path()` respeta precedencia nueva, `load_settings_into_ui`/`apply_settings` cargan/guardan nuevos settings, callbacks para descargar `rclone.exe`, elegir `.conf`, cifrar/descifrar config)
- Modify: `tests/logic_tests.cpp` y `CMakeLists.txt` (`src/rclone_manager.cpp` en app y tests)

**Interfaces en `src/rclone_manager.h` (namespace rl):**
- Puros (testeados unitariamente):
  - `std::string parse_sha256sums_entry(const std::string &sums_text, const std::string &zip_filename)` → devuelve 64 hex minúsculas o `""`.
  - `std::string managed_rclone_dir()` → `%LOCALAPPDATA%\RcloneLite\bin` (fallback `%APPDATA%\RcloneLite\bin` si `LOCALAPPDATA` no existe).
  - `std::string managed_rclone_exe_for(const std::string &version)` → `<managed_dir>\<version>\rclone.exe`.
  - `std::string choose_rclone_executable(const Settings &s, const std::string &auto_detected)` → regla exacta: si `!s.rclone_path.empty()` → `s.rclone_path`; si `s.use_managed_rclone` y existe `managed_rclone_exe_for(s.rclone_managed_version)` → esa ruta; si no → `auto_detected`. (Para testear sin depender del disco real, pasar `std::function<bool(const std::string&)> exists` opcional o separar función pura `resolve_rclone_choice(rclone_path, use_managed, managed_path, managed_exists, auto_detected)` que la envuelve — testear la pura `resolve_rclone_choice`).
- Descarga real (ejecutada solo en `spawn` desde controller):
  - `OpResult install_managed_rclone(const std::string &version, const std::function<void(int64_t, int64_t)> &progress, std::string &installed_exe_out)`.
  - URLs fijas `https://downloads.rclone.org/<version>/SHA256SUMS` y `.../<version>/rclone-<version>-windows-amd64.zip` (validar que `version` empieza por `'v'` seguido de dígitos y puntos para impedir inyección en URL/ruta). Descarga por HTTPS (`WinHttpOpen` con proxy automático del sistema como en `updater.cpp`, timeouts, redirección permitida solo a `https://downloads.rclone.org/` o hosts oficiales de descarga), suma SHA-256 por CNG comparada con `SHA256SUMS`, extrae zip en carpeta temporal `%TEMP%\rclone-lite-bin-<uuid>` con `tar.exe -xf <zip> -C <tmp>` (`run_process` verificando exit_code 0), mueve `rclone-<version>-windows-amd64\rclone.exe` a `<managed_dir>\<version>\rclone.exe` (creando dirs; escribiendo primero a `rclone.exe.new` y `MoveFileExW` replace), limpia carpeta temporal. Nunca toca el `rclone.exe` instalado junto a la app.

**UI y Backend nuevos (añadir en `ui/backend.slint` y usar en `ui/pages.slint`):**
- En tarjeta “Motor rclone” (después de la ruta de `rclone.exe`):
  - `in-out property <bool> set-use-rc-daemon: true;` → `Check { text: "Usar motor en segundo plano (rclone RC) cuando sea compatible; simulaciones y Drive optimizado usan modo directo"; ... }`
  - `in property <string> motor-status-text;` → línea con estado actual del motor.
  - `FieldLabel { text: "Archivo de configuración de rclone (.conf, opcional)" }` + `TextField value: Backend.set-rclone-config-path` (`in-out property <string> set-rclone-config-path;`) + botón `"Examinar..."` (`callback settings-browse-config();`) + texto explicativo corto: cambiarlo solo es posible sin transferencias ni montajes activos.
  - Botones de cifrado del `.conf`: `"Cifrar archivo de configuración"` (`callback encrypt-rclone-config();`) y `"Quitar cifrado del .conf"` (`callback decrypt-rclone-config();`) + `Check` `in-out property <bool> set-remember-config-pass: false;` (“Guardar contraseña de config protegida en este PC para los trabajos en segundo plano”) + `in property <string> config-crypto-status;` (indica “Sin cifrar”, “Cifrado (desbloqueado en memoria)” o “Cifrado (contraseña no introducida en esta sesión)”). Botón `"Desbloquear config en esta sesión"` (`callback unlock-rclone-config();`) que pide contraseña con `ask(...)` y la guarda en memoria (`session_config_pass_`, nunca en JSON salvo que `set-remember-config-pass` esté marcado → guarda DPAPI en `settings.rclone_config_pass_enc`).
  - Subsección “rclone gestionado por Rclone Lite”:
    - `in property <string> managed-rclone-status;` (`"No instalado (versión recomendada v1.76.0)"`, progreso o ruta activa), `in property <bool> managed-rclone-busy: false;`
    - `Btn { text: "Descargar rclone " + "v1.76.0" + " verificado"; enabled: !Backend.managed-rclone-busy; clicked => { Backend.install-managed-rclone(); } }` (`callback install-managed-rclone();`)
    - `Check { text: "Usar la copia gestionada de rclone en vez de la detectada automáticamente (la ruta manual de arriba siempre tiene prioridad)"; checked: Backend.set-use-managed-rclone; toggled(v) => { Backend.set-use-managed-rclone = v; } }` (`in-out property <bool> set-use-managed-rclone: false;`)
- En tarjeta “Transferencias”:
  - Añadir campo `"Trabajos en paralelo (1–8)"` con `in-out property <string> set-max-parallel-jobs: "2";` (dejando claro en etiqueta que es trabajos simultáneos, distinto de `transfers` internos de rclone por trabajo).
- Lógica en `controller.cpp`:
  - `effective_exe_path()` usa `choose_rclone_executable(store_.settings, Rclone::auto_detect())`.
  - `apply_settings()` valida `set-max-parallel-jobs` con `std::clamp` a `[1, 8]`; valida `set-bwlimit` con `valid_bwlimit` como ya haga; si `rclone_config_path` cambió respecto al activo:
    - Comprobar bloqueadores: `update_blockers() > 0 || any_mount_active()` (`!mount_rt_.empty()` con estado distinto de `"unmounted"` — revisar valores de `MountRt.state` en `start_mount`/`stop_mount`: son `"unmounted"`, `"mounting"`, `"mounted"` etc.; considerar activo cualquier `state != "unmounted"`). Si bloqueado → restaurar campo en UI al valor actual y `toast("Cierra o espera a que terminen las transferencias y montajes antes de cambiar el perfil de rclone.conf.", true)`, no aplicar.
    - Si no bloqueado → guardar `rclone_config_path` en `store_.settings`, llamar `rc_.set_config_path(...)`, parar `daemon_` y volver a arrancarlo con la nueva ruta si `use_rc_daemon` (en `spawn` o `daemon_.start` ya es asíncrono; llamar `daemon_.stop()` puede esperar < 5 s si no muere bien — llamarlo en `spawn` y después `daemon_.start` para no bloquear UI), refrescar `rc_.list_remotes` vía `load_remotes_async()` y avisar en toast que cambiar de archivo `.conf` no modifica los nombres de remotos guardados en trabajos existentes.
  - `encrypt-rclone-config` usa `ask(...)` para contraseña nueva (`ask` tiene un campo de texto; pedir confirmación solo si longitud >= 8 o aceptar cualquier no vacía con aviso de guardar bien la contraseña — `ask` una vez con hint “Mínimo 8 caracteres recomendado. Guárdala: sin ella no podrás leer tus remotos.”). Lanza `spawn` con `rc_.change_config_encryption("set", session_config_pass_, nueva)` (si ya estaba cifrado pide antes la actual si no está en `session_config_pass_`). Tras éxito guarda en `session_config_pass_` en memoria y actualiza `rclone_config_pass_enc` por DPAPI **solo** si `set-remember-config-pass` está marcado; reinicia `rc_`/`daemon_` config pass en memoria (`rc_.set_config_pass(nueva)` y reinicio del daemon con pass). Mismo flujo para `"remove"` (`change_config_encryption("remove", old, "")`).
  - `install-managed-rclone` corre en `spawn` con progreso vía `post`, al terminar muestra estado y selecciona `use_managed_rclone = true` automáticamente si `set-rclone-path` está vacío (avisando en toast), refresca `rc_` y `refresh_rclone_state()`.

- [ ] **Step 1: Tests unitarios en `tests/rclone_config_tests.cpp` (o `tests/manager_tests.cpp`) para funciones puras de `rclone_manager`:**
  - `parse_sha256sums_entry` con formato oficial `hash  nombre` y `hash *nombre` (binario) encuentra el zip exacto y no confunde `rclone-v1.76.0-windows-amd64.zip` con `...-arm64.zip` ni `...-darwin-amd64.zip`; devuelve minúsculas y rechaza hashes cortos/no hex.
  - `resolve_rclone_choice`: ruta manual siempre gana a gestionada y a sistema; gestionada solo gana a `auto_detected` si `use_managed=true` y `managed_exists=true`; si `use_managed=true` pero `managed_exists=false` cae a `auto_detected`.
- [ ] **Step 2: Compilar unit tests y verlos fallar.**
- [ ] **Step 3: Implementar `rclone_manager`, `backend.slint`, `pages.slint` y callbacks en `controller.cpp`.**
- [ ] **Step 4: Compilar app + tests completos y ejecutar `ctest --test-dir build --output-on-failure` con `RCLONE_EXE` → PASS.**
- [ ] **Step 5: Prueba E2E local real del helper y gestor `rclone.exe`** (script PowerShell temporal en `Temp/opencode` que no deja archivos en el repo):
  - Config temporal `.conf` con un remote local dummy; llamar a la función de encriptado mediante un test local o invocando el flujo real del helper (`RcloneLite.exe --config-pass-helper` con archivo de estado de prueba generado por DPAPI) verificando que rclone 1.76.0 `config encryption set` y `check` funcionan con `--password-command` y el archivo `.conf` queda cifrado (contenido ya no contiene `type = local` en claro) y `decrypt` (`remove`) lo devuelve legible. Documentar salida en la verificación.
- [ ] **Step 6: Commit** `feat: add engine settings, verified rclone downloader and config encryption UI`

---

### Task 12: Versión 1.7.0, notas de release, AGENTS.md y verificación local completa

**Files:**
- Modify: `CMakeLists.txt` (`project(RcloneLite VERSION 1.7.0 LANGUAGES CXX RC)`)
- Modify: `installer/RcloneLite.iss` (`#define AppVersion "1.7.0"`)
- Modify: `resources/app.rc` (corregir versión históricamente desactualizada: `FILEVERSION 1,7,0,0`, `PRODUCTVERSION 1,7,0,0`, `"FileVersion", "1.7.0"`, `"ProductVersion", "1.7.0"`, manteniendo `#pragma code_page(65001)`)
- Modify: `README.md` (3 menciones a `1.6.0` en líneas 48, 54, 78 y 1 mención en inglés línea 122 → `1.7.0` y URL `.../download/v1.7.0/RcloneLite-Setup-1.7.0.exe`; mantener secciones de funciones coherentes añadiendo 2 viñetas sobre trabajos simultáneos y motor RC/seguridad)
- Modify: `RELEASE_NOTES.md` (reescribir para **Rclone Lite 1.7.0**, en español, destacando para quien se actualiza desde 1.6.0: trabajos en paralelo configurable 1–8 con cola y pausa, cancelación individual conservada, motor en segundo plano RC con fallback seguro, límite de velocidad en vivo, descarga opcional de `rclone.exe` con verificación SHA-256, elección de otro archivo `rclone.conf` y cifrado del config con protección de contraseña; indicar que la instalación se hace encima conservando datos y que la 1.6.0 la detectará automáticamente)
- Modify: `AGENTS.md` (crear/actualizar archivo — actualmente existe sin commitear en el working tree — incorporando nueva estructura de tests `tests/*_tests.cpp` con `run_*_tests()`, módulos `rc`, `daemon`, `queue`, `slots`, `secrets`, `passwords`, regla de slots y nota del paquete de release)
- Verify: `updater.cpp` — comprobar que `is_newer("1.7.0", "1.6.0")` ya es cierto (añadir asserts en `tests/logic_tests.cpp`? `updater.cpp` no está enlazado a `RcloneLiteLogicTests`, así que no se puede llamar `updater::is_newer` ahí sin añadir `updater.cpp` — no hace falta, ya existe y está en producción. Verificar mediante el formato JSON de GitHub tras publicar la release con `Invoke-RestMethod https://api.github.com/repos/GonzaloCN-Dev/rclone-lite/releases/latest` comprobando `tag_name == "v1.7.0"`, `draft == false`, `prerelease == false` y presencia de assets `RcloneLite-Setup-1.7.0.exe` y `.exe.sha256` con `browser_download_url` empezando por `https://github.com/GonzaloCN-Dev/rclone-lite/releases/download/`).

- [ ] **Step 1: Aplicar cambios de versión y textos.**
- [ ] **Step 2: Borrar `build/CMakeCache.txt` o reconfigurar explícitamente con `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release` (con cargo y CMake de VS en PATH) y compilar Release completo (`cmd /c build.bat`).**
- [ ] **Step 3: Ejecutar tests completos con rclone real:**
  `$env:RCLONE_EXE = "C:\Users\GonzaloCN\AppData\Local\Temp\opencode\tools\rclone.exe"; ctest --test-dir build --output-on-failure` → **0 tests failed**, y `RcloneLiteRcloneIntegrationTests` **no omitido** (aparece Passed, no `***Skipped`).
- [ ] **Step 4: Compilar instalador local para validar Inno Setup y estructura del asset antes de subir:**
  `powershell -ExecutionPolicy Bypass -File .\installer\build-installer.ps1` → produce `dist\RcloneLite-Setup-1.7.0.exe`. Comprobar tamaño razonable (> 5 MB) y calcular SHA-256. (No ejecutar el instalador localmente sobre la instalación del usuario; lo probará la descarga automática en su momento o el usuario cuando quiera.)
- [ ] **Step 5: Smoke test del binario compilado** en perfil temporal aislado (redirigiendo `APPDATA` del proceso lanzado a una carpeta temporal con `$psi.EnvironmentVariables["APPDATA"]` vía `System.Diagnostics.ProcessStartInfo` — env privado para ese proceso sin tocar el de PowerShell) arrancando `build\RcloneLite.exe` durante 15 s: comprobar que el proceso sigue vivo, no genera crash dumps en `Temp` y su log `errors.log` (en el APPDATA temporal) no contiene excepciones fatales; cerrarlo con `CloseMainWindow()` y luego `Kill()` si sigue vivo.
- [ ] **Step 6: Commit local** `chore: release 1.7.0`

---

### Task 13: Revisión independiente, CI en GitHub, merge a `main` y publicación del tag `v1.7.0`

**Objetivo:** Que `https://api.github.com/repos/GonzaloCN-Dev/rclone-lite/releases/latest` devuelva `v1.7.0` estable con los 2 assets exactos que exige `updater.cpp` de la versión 1.6.0, para que cualquier instancia 1.6.0 abierta (o al arrancar/comprobar actualizaciones) detecte `is_newer("1.7.0", "1.6.0") == true` y la instale.

- [ ] **Step 1: Revisión de código independiente con subagente `reviewer`** sobre el diff completo de la rama (seguridad, concurrencia, contratos RC, compatibilidad `queue.json`/`Store` y wiring Slint/C++). Corregir hallazgos críticos/altos, volver a compilar y ejecutar `ctest` local.
- [ ] **Step 2: Preparar autenticación git sin persistir tokens ni tocar config global:**
  - Verificar cuenta remota: `gh api repos/GonzaloCN-Dev/rclone-lite --jq .default_branch` (confirmar que es `main` y que el usuario del repo es `GonzaloCN-Dev`).
  - Configurar credencial solo para los comandos push usando `git -c http.extraHeader="Authorization: Bearer $(gh auth token)" push ...` (el token nunca queda escrito en `.git/config` ni en URLs remotas). Alternativa segura: `git credential approve` en memoria — `http.extraHeader` en línea de comando es suficiente para el push puntual; tener cuidado de no imprimir la variable en logs del shell.
- [ ] **Step 3: Subir rama y abrir Pull Request (CI corre `build-test` en `pull_request`):**
  - `git checkout -b feat/hito1-engine-1.7.0` (hacerse antes de Task 12 o mover commits a la rama aquí con `git branch` antes de mergear a main: si commits se hicieron sobre `main` local, crear `feat/hito1-engine-1.7.0` apuntando a `HEAD` y devolver `main` local a `origin/main` con `git branch -f main origin/main` tras cambiar a la rama feature, de modo que `main` local quede limpio hasta el merge real).
  - Push con header de autorización y `gh pr create --base main --head feat/hito1-engine-1.7.0 --title "Release 1.7.0: motor RC, trabajos simultáneos y config segura" --body ...`.
  - Esperar a checks del PR con `gh pr checks <num> --watch` (timeout generoso ~15-20 min; el primer job compila Slint en runner limpio, puede tardar 8–15 min). Si CI falla, descargar logs con `gh run view <id> --log-failed`, corregir, subir commit fix a la rama y repetir hasta verde.
- [ ] **Step 4: Fusionar PR a `main` y comprobar CI post-merge:**
  - `gh pr merge <num> --merge --delete-branch` (mantiene historial limpio estilo repo). Actualizar `main` local con `git pull` (con header de auth).
- [ ] **Step 5: Crear y subir tag anotado `v1.7.0` sobre `main` actualizado:**
  - Comprobar antes que `origin/main` tiene `project(RcloneLite VERSION 1.7.0 ...)` en `CMakeLists.txt` y `AppVersion "1.7.0"` en `installer/RcloneLite.iss` y `RELEASE_NOTES.md` con título `# Rclone Lite 1.7.0`.
  - `git tag -a v1.7.0 -m "Rclone Lite 1.7.0"` y push del tag con header de auth.
  - Esto dispara `.github/workflows/windows.yml` en `refs/tags/v1.7.0`: ejecuta `build-test` (instala rclone `v1.76.0` con verificación SHA-256, compila Release, corre `ctest` con `RCLONE_EXE` y `RCLONE_LITE_TEST_TASK_SCHEDULER=1`, instala Inno Setup y genera `dist\RcloneLite-Setup-1.7.0.exe` y `.sha256`) y tras éxito `publish-release` ejecuta `gh release create v1.7.0 ... --title "Rclone Lite 1.7.0" --notes-file RELEASE_NOTES.md`.
- [ ] **Step 6: Vigilar la release y verificar el contrato del updater antiguo:**
  - Localizar run del tag: `gh run list --branch v1.7.0 --limit 3` y esperar con `gh run watch <run-id> --exit-status` (timeout ~25 min). Si falla por causa código/config, arreglar en `main` vía PR, mover/re-crear tag solo si el tag no publicó release (si falló `build-test` no existe release; borrar tag remoto y local y volver a etiquetar commit corregido sobre rama/PR seguro). Nunca borrar ni recrear una release pública ya publicada sin necesidad; si la release falló antes de publicarse, `publish-release` no corrió.
  - Cuando el run del tag termine OK:
    - Consultar `Invoke-RestMethod -Headers @{ "User-Agent" = "RcloneLite-Check" } https://api.github.com/repos/GonzaloCN-Dev/rclone-lite/releases/latest` y confirmar:
      - `tag_name -eq 'v1.7.0'`, `draft -eq $false`, `prerelease -eq $false`.
      - Existe asset `name -eq 'RcloneLite-Setup-1.7.0.exe'` con `browser_download_url` exacta `https://github.com/GonzaloCN-Dev/rclone-lite/releases/download/v1.7.0/RcloneLite-Setup-1.7.0.exe`.
      - Existe asset terminado en `.sha256` (o `digest` sha256 del asset). Como CI sube también `.exe.sha256` y GitHub API añade `digest` a los assets, `updater.cpp` encuentra SHA-256 por ambos caminos.
      - (Opcional extra de verificación directa del updater real de 1.6.0: ejecutar `build\RcloneLite.exe` compilado con `APP_VERSION` sobrescrito a `"1.6.0"` en un build temporal? No hace falta ni recomendable lanzar instalador silencioso; con verificar `is_newer` — lógica `parse_version` probada en código leído — y el JSON exacto de `releases/latest` basta y es seguro. Para prueba matemática exacta de `is_newer`, compilar un mini ejecutable de test enlazando `updater.cpp` con `APP_VERSION="1.6.0"` que solo llame a `rl::updater::fetch_latest()` y `rl::updater::is_newer(r.version, "1.6.0")` sin descargar ni instalar — script temporal fuera del repo en `Temp\opencode`, usando `cl.exe` de VS con `updater.cpp` + `proc.cpp` + includes json de `build/_deps/nlohmann_json-src/include` — prueba real en vivo de la función del updater antigua devolviendo `r.ok == true`, `r.version == "1.7.0"`, `sha256` de 64 hex y `is_newer` true. **Sí hacer esta prueba:** no instala nada, solo hace GET a GitHub y verifica el JSON de verdad como hace la 1.6.0.)
- [ ] **Step 7: Informe final al usuario** con URL de la release, versión publicada, resultados de tests locales y CI, qué se verificó y cómo se comporta su app 1.6.0 al arrancar o comprobar actualizaciones (seguirá avisando e instalando `RcloneLite-Setup-1.7.0.exe` cerrando y reabriendo la app; nota honesta de que una instancia de 1.6.0 ya abierta comprueba updates en su ciclo automático y/o en Ajustes → Actualizar ahora según `controller.cpp` — verificar intervalo en `controller.cpp` para decirlo exacto).
