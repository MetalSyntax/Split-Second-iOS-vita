/**
 * @file main.c
 * @brief Application entry point and runtime bootstrap for the PS Vita iOS loader.
 */
#include <psp2/apputil.h>
#include <psp2/common_dialog.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <psp2/system_param.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "darwin.h"
#include "gles.h"
#include "hle.h"
#include "input.h"
#include "log.h"
#include "macho.h"
#include "objc.h"
#include "patch.h"

int _newlib_heap_size_user = 256 * 1024 * 1024;
// Guest main thread requires substantial stack headroom (4 MB)
unsigned int sceUserMainThreadStackSize = 4 * 1024 * 1024;

// Rotating log file manager (splitsecond_001.log .. splitsecond_999.log)
static int next_log_number(void) {
    sceIoMkdir(DATA_PATH, 0777);
    sceIoMkdir(LOGS_PATH, 0777);
    int last = 0, n;
    uint64_t newest = 0;
    SceUID d = sceIoDopen(LOGS_PATH);
    SceIoDirent e;
    while (d >= 0 && sceIoDread(d, &e) > 0) {
        const SceDateTime *t = &e.d_stat.st_mtime;
        uint64_t key = (uint64_t)t->year << 48 | (uint64_t)t->month << 40 | (uint64_t)t->day << 32 |
                       (uint64_t)t->hour << 24 | t->minute << 16 | t->second << 8 | t->microsecond / 10000;
        if (sscanf(e.d_name, "splitsecond_%3d.log", &n) == 1 && n >= 1 && n <= 999 && key >= newest) {
            newest = key;
            last = n;
        }
    }
    if (d >= 0)
        sceIoDclose(d);
    return (last % 999) + 1;
}

int main(int argc, char *argv[]) {
    // Standard PS Vita overclock for optimal emulation frame pacing
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);

    // Prepare save data and logs directories
    sceIoMkdir(DATA_PATH, 0777);
    sceIoMkdir(DOCS_PATH, 0777);
    char log_path[128];
    snprintf(log_path, sizeof(log_path), LOGS_PATH "splitsecond_%03d.log", next_log_number());
    log_open(log_path);
    l_info("=== iOS Mach-O Loader for PS Vita Initializing ===");

    // Verify ShaRKBR33D runtime availability
    if (sceIoGetstat("ur0:/data/libshacccg.suprx", &(SceIoStat){0}) < 0 &&
        sceIoGetstat("ur0:/data/external/libshacccg.suprx", &(SceIoStat){0}) < 0) {
        fatal_error("Missing libshacccg.suprx (install it via ShaRKBR33D on console).");
    }

    // Initialize AppUtil and system common dialogs
    SceAppUtilInitParam init;
    SceAppUtilBootParam boot;
    memset(&init, 0, sizeof(init));
    memset(&boot, 0, sizeof(boot));
    sceAppUtilInit(&init, &boot);

    SceCommonDialogConfigParam dlg;
    sceCommonDialogConfigParamInit(&dlg);
    sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG, (int *)&dlg.language);
    sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_ENTER_BUTTON, (int *)&dlg.enterButtonAssign);
    sceCommonDialogSetConfigParam(&dlg);

    // Initialize subsystems
    gles_init();
    darwin_init();
    input_init();
    objc_init();

    // Locate and load guest Mach-O executable
    l_info("Loading primary Mach-O executable...");
    static const char *const exec_candidates[] = {
        BUNDLE_PATH "splitsecond",
        DATA_PATH "game_app/splitsecond",
        "app0:splitsecond.app/splitsecond",
    };
    static const char *const bundle_dirs[] = {
        BUNDLE_PATH,
        DATA_PATH "game_app/",
        "app0:splitsecond.app/",
    };
    int exec_idx = -1;
    for (int i = 0; i < 3; i++) {
        if (sceIoGetstat(exec_candidates[i], &(SceIoStat){0}) >= 0) {
            exec_idx = i;
            break;
        }
    }
    if (exec_idx < 0) {
        l_error("No se encontró el ejecutable Mach-O en ninguna ruta esperada:");
        for (int i = 0; i < 3; i++)
            l_info("  %s -> FALTA", exec_candidates[i]);
        l_info("Diagnóstico de %s:", DATA_PATH);
        l_info("  DATA_PATH dir: %s", sceIoGetstat(DATA_PATH, &(SceIoStat){0}) >= 0 ? "OK" : "FALTA");
        l_info("  rebase.bin: %s", sceIoGetstat(DATA_PATH "rebase.bin", &(SceIoStat){0}) >= 0 ? "OK" : "FALTA");
        fatal_error("Failed to open %s (deploy ux0_data/splitsecond/ via tools/deploy_data.py)", exec_candidates[0]);
    }
    int res = macho_load(exec_candidates[exec_idx], DATA_PATH "rebase.bin");
    if (res < 0) {
        fatal_error("Failed to load Mach-O executable at %s", exec_candidates[exec_idx]);
    }
    chdir(bundle_dirs[exec_idx]);

    // Initialize game-specific hooks and memory patches
    patch_init();

    // Initialize ObjC 2.0 classes, selectors, and CFStrings from the loaded Mach-O image
    objc_init_image();

    // Execute C/C++ static constructors (__mod_init_func)
    macho_run_inits();

    // Locate _main (stripped binaries start at crt1 'start', which calls main via bl/blx)
    uintptr_t entry = macho_sym("_main");
    if (!entry) {
        uintptr_t start = macho_entry();
        if (start && !(start & 1)) {
            for (uint32_t *p = (uint32_t *)start; p < (uint32_t *)start + 48; p++) {
                uint32_t w = *p;
                int32_t off = (int32_t)(w << 8) >> 6;
                if ((w >> 24) == 0xEB) {
                    entry = (uintptr_t)p + 8 + off;
                    break;
                }
                if ((w >> 25) == 0x7D) {
                    entry = ((uintptr_t)p + 8 + off + ((w >> 23) & 2)) | 1;
                    break;
                }
            }
        }
        if (!entry)
            entry = start;
    }

    if (entry) {
        static char *g_argv[] = {"/var/mobile/Applications/00000000-0000-0000-0000-000000000000/splitsecond.app/splitsecond", NULL};
        static char *g_envp[] = {NULL};
        l_info("Jumping to guest entry point at 0x%08X (Mach-O offset 0x%08X)",
               (unsigned)entry, (unsigned)(entry - MACHO_SLIDE));
        call_guest((void *)entry, 1, (uint32_t)g_argv, (uint32_t)g_envp, (uint32_t)g_envp);
    } else {
        l_warn("Neither '_main' nor entry point found; entering default event loop...");
    }

    // Main fallback event loop if game relies on timers or callbacks
    for (;;) {
        input_poll();
        ime_poll();
        patch_frame();
        gles_present();
        sceKernelDelayThread(16000); // ~60 fps
    }

    return 0;
}
