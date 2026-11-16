# Split/Second — Progreso del Port (iOS Mach-O)

Documentación completa y arquitectura en `PORTING_PLAN.md`.

## Resumen de Estado

- **Juego:** Split/Second (v1.4.0)
- **Plataforma Original:** iOS (Mach-O armv6)
- **Motor:** Black Rock Studio / Disney Arcade Racing Engine (C++ / GLES 1.1 & 2.0)
- **Title ID:** `PSVSPLSEC`
- **Slug:** `splitsecond`
- **Build Actual:** `build/splitsecond.vpk` & `build/eboot.bin` en proceso de compilación y empaquetado.
- **Estado:** Scaffolding, análisis dinámico de entrada (LC_UNIXTHREAD (pc = 0x00043bfc)) y loader completados; compilación en curso para pruebas en PS Vita física.

---

## Fases del Port

### Phase 1: Repo and tools ✅
- [x] IPA extraído, symlink `game_app` funcional hacia `splitsecond.app`.
- [x] Binario descifrado verificado (`cryptid 0`).
- [x] `rebase.bin` generado con 6553 palabras de relocalización (`docs/macho_report.txt`).
- [x] Scripts de compilación y empaquetado `build.sh` y `CMakeLists.txt` operativos con vitaGL SoftFP vendored.

### Phase 2: Decompilation and inventory ✅
- [x] Dumps generados en `decompiled/macho/` (frameworks, ObjC classes, symbols, imports).
- [x] Clasificación de imports (GLES, Darwin libc/pthread, ObjC, CoreAudio, OpenAL, CoreMotion).
- [x] Funciones OpenGL ES vinculadas a vitaGL.

### Phase 3: Real engine analysis ✅
- [x] Motor identificado: **Black Rock Studio / Disney Arcade Racing Engine (C++ / GLES 1.1 & 2.0)**.
- [x] Ciclo de vida: LC_UNIXTHREAD (pc = 0x00043bfc) -> inicialización de runtime C++ -> bucle principal de renderizado y lógica.
- [x] Audio: shims CoreAudio, AudioQueue y OpenAL mapeados a `sceAudioOut`.
- [x] Entrada: Arcade racing (LX steer, ✕ accelerate, □ brake/reverse, △ Level 2 Power Play, ○ Level 1 Power Play, L drift, R look back, START pause).

### Phase 4: Loader and ObjC bootstrap ✅
- [x] `macho_load()` maps `__TEXT`/`__DATA` at `0x98000000`, applies `rebase.bin`, binds indirect symbol tables.
- [x] Parser dinámico de entrada integrado en `macho.c` (`macho_entry()`).
- [x] Trampolines `ml_align_call` en `asm.S` para realinear la pila de 4 a 8 bytes de forma segura.
- [x] Protección de símbolos de datos (`is_data_symbol`) con `make_unimpl_data` para clases ObjC y vtables C++.
- [x] Shims POSIX y runtime C++ en `source/patch.c`: `open`, `read`, `write`, `lseek`, `fstat`, `remove`, `getenv`, `setenv`, `printf`, `fprintf`, `operator new`, `operator delete`.
- [x] Gestor de logs rotativos (`ux0:data/splitsecond/logs/splitsecond_NNN.log`).

### Phase 5: Graphics (Build ✅, Prueba de hardware en progreso)
- [x] `vendor/vitaGL` compilado en modo `SOFTFP_ABI=1` con redirección de viewport float a VFP (`sceGxmSetViewport_sfp`).
- [x] Inicialización con `vglInitExtended` en resolución nativa 960x544.
- [x] Funciones OpenGL ES vinculadas en `source/gles.c`.
- [ ] Verificación en pantalla en hardware real de PS Vita.

### Phase 6: Touch ✅
- [x] Capa de entrada en `source/input.c` con escalado y traslación de coordenadas táctiles frontales a espacio lógico.
- [ ] Verificación de interacción en menús e interfaz.

### Phase 7: Physical controls ✅
- [x] Esquema de controles diseñado: Arcade racing (LX steer, ✕ accelerate, □ brake/reverse, △ Level 2 Power Play, ○ Level 1 Power Play, L drift, R look back, START pause).
- [ ] Ajuste de sensibilidad y zonas muertas en hardware físico.

### Phase 8: Audio
- [x] Rutas de OpenAL y AudioQueue registradas.
- [x] Enrutamiento a `sceAudioOut` en `source/coreaudio.c`.
- [ ] Prueba de audio y efectos de sonido en consola.

### Phase 9: Videos / FMV
- [x] Símbolos de MediaPlayer registrados.
- [ ] Salto seguro en caso de ausencia de vídeos.

### Phase 10: Assets, data, language and saves ✅
- [x] Datos de la app redirigidos a `ux0:data/splitsecond/splitsecond.app/`.
- [x] Partidas guardadas y configuración a `ux0:data/splitsecond/saves/`.
- [x] Detección de idioma del sistema mediante `sceAppUtilSystemParamGetInt`.
- [ ] Validación de guardado persistente.

### Phase 11: Performance ✅
- [x] Overclock configurado por defecto en `main.c` (CPU 444 MHz, GPU 222 MHz).
- [ ] Monitoreo de tasa de cuadros en hardware real.

### Phase 12: Configurator and options
- [ ] Opciones de configuración persistente en saves.

### Phase 13: Trophies
- [ ] Mapeo de logros a `sceNpTrophy`.

### Phase 14: LiveArea and VPK ✅
- [x] Configuración de `param.sfo` con TITLEID `PSVSPLSEC`.
- [x] Assets de LiveArea listos.
- [x] Generación de `eboot.bin` y empaquetado VPK.

### Phase 15: Real-hardware testing and release (Siguiente paso)
- [ ] Desplegar datos: `psvita-toolkit deploy --data`
- [ ] Desplegar VPK: `psvita-toolkit deploy`
- [ ] Iteración build-run-triage con logs en consola física.
