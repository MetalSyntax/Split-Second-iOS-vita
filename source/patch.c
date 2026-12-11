/**
 * @file patch.c
 * @brief Game-specific hooks, memory patches, and custom symbol intercepts for Split/Second.
 */
#include <fcntl.h>
#include <kubridge.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "darwin.h"
#include "imports.h"
#include "log.h"
#include "macho.h"
#include "objc.h"
#include "patch.h"

// C++ allocation & exception personality stubs
static void *cpp_new(size_t sz) { return malloc(sz); }
static void cpp_delete(void *p) { free(p); }
static int dummy_personality(void) { return 0; }

// POSIX file descriptor shims
static int p_open(const char *path, int flags, int mode) {
    char p[512];
    int fd = open(darwin_path(path, p, sizeof(p)), flags, mode);
    l_debug("open(%s, 0x%x) -> %d", p, flags, fd);
    return fd;
}

static off_t p_lseek(int fd, off_t offset, int whence) {
    return lseek(fd, offset, whence);
}

static ssize_t p_read(int fd, void *buf, size_t count) {
    return read(fd, buf, count);
}

static ssize_t p_write(int fd, const void *buf, size_t count) {
    return write(fd, buf, count);
}

static int p_remove(const char *path) {
    char p[512];
    return remove(darwin_path(path, p, sizeof(p)));
}

static char *p_getenv(const char *name) {
    return getenv(name);
}

static int p_setenv(const char *name, const char *val, int overwrite) {
    return setenv(name, val, overwrite);
}

static int p_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char buf[1024];
    int r = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    l_info("[GUEST PRINTF] %s", buf);
    return r;
}

static int p_fprintf(FILE *stream, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char buf[1024];
    int r = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    l_info("[GUEST FPRINTF] %s", buf);
    return r;
}

static int p_UIApplicationMain(int argc, char *argv[], void *principalClassName, void *delegateClassName) {
    l_info("UIApplicationMain called (argc=%d)", argc);
    return objc_ui_application_main(argc, argv, principalClassName, delegateClassName);
}

// Game-specific import tables for Split/Second
const import_entry patch_imports[] = {
    {"_open", (uintptr_t)p_open, 0},
    {"_read", (uintptr_t)p_read, 0},
    {"_write", (uintptr_t)p_write, 0},
    {"_lseek", (uintptr_t)p_lseek, 0},
    {"_remove", (uintptr_t)p_remove, 0},
    {"_getenv", (uintptr_t)p_getenv, 0},
    {"_setenv", (uintptr_t)p_setenv, 0},
    {"_printf", (uintptr_t)p_printf, 0},
    {"_fprintf", (uintptr_t)p_fprintf, 0},
    {"__Znwm", (uintptr_t)cpp_new, 0},
    {"__Znam", (uintptr_t)cpp_new, 0},
    {"__ZdlPv", (uintptr_t)cpp_delete, 0},
    {"__ZdaPv", (uintptr_t)cpp_delete, 0},
    {"___gxx_personality_sj0", (uintptr_t)dummy_personality, 0},
    {"_UIApplicationMain", (uintptr_t)p_UIApplicationMain, 0},
};
const int patch_imports_count = sizeof(patch_imports) / sizeof(patch_imports[0]);

static void patch_arm32(uint32_t vm_addr, uint32_t insn) {
    void *dst = (void *)(vm_addr + MACHO_SLIDE);
    kuKernelCpuUnrestrictedMemcpy(dst, &insn, 4);
    kuKernelFlushCaches(dst, 4);
}

void patch_init(void) {
    l_info("Initializing patches for Split/Second...");
    // Ocultar botones virtuales con opacidad 0% (forzar alpha = 0.0f en CHUD::DrawCarStatus)
    patch_arm32(0x000c74a0, 0xee700ae0); // vsub.f32 s1, s1, s1
    patch_arm32(0x000c752c, 0xee333a43); // vsub.f32 s6, s6, s6
    l_info("Patched virtual HUD button opacity to 0%%");

    // Evitar Alignment Fault en fin de carrera (0x0018dc74..0x0018deb8):
    // El compilador ARMv6 emitió stmia sobre r8+17 (1 mod 4). Reemplazar con bucle memcpy(36).
    static const uint32_t race_end_fix[] = {
        0xe59d400c, // ldr  r4, [sp, #12]   ; count
        0xe596a01c, // ldr  sl, [r6, #28]   ; src
        0xe596b020, // ldr  fp, [r6, #32]   ; stride
        0xe1a00005, // mov  r0, r5          ; dst (r8 + 17)
        0xe1a0100a, // mov  r1, sl
        0xe3a02024, // mov  r2, #36
        0xeb0f3a5b, // bl   0x0055c600      ; memcpy
        0xe2855024, // add  r5, r5, #36
        0xe08aa00b, // add  sl, sl, fp
        0xe2544001, // subs r4, r4, #1
        0x1afffff7, // bne  -0x24
        0xea000084, // b    0x0018deb8
    };
    for (size_t i = 0; i < sizeof(race_end_fix) / sizeof(race_end_fix[0]); i++) {
        patch_arm32(0x0018dc74 + (uint32_t)(i * 4), race_end_fix[i]);
    }
    l_info("Patched unaligned stmia in race-end serializer (0x0018dc74)");
}

void patch_frame(void) {
    // Per-frame logic if required
}
