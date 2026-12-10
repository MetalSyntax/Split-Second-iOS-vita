/**
 * @file objc.c
 * @brief Objective-C 2.0 runtime, Foundation/UIKit/EAGL HLE, FreeType typography, and IME bridge.
 */
#include <ft2build.h>
#include FT_FREETYPE_H
#include <kubridge.h>
#include <psp2/common_dialog.h>
#include <psp2/ime_dialog.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "darwin.h"
#include "darwin_printf.h"
#include "gles.h"
#include "hle.h"
#include "imports.h"
#include "input.h"
#include "log.h"
#include "macho.h"
#include "objc.h"
#include "patch.h"

typedef void *id;
typedef const char *SEL;

#define RO_META   0x00000001u
#define RO_NATIVE 0x10000000u
#define RO_AUTO   0x20000000u

typedef struct {
    uint32_t entsize;
    uint32_t count;
    uint32_t m[];
} method_list;

typedef struct {
    uint32_t entsize;
    uint32_t count;
    uint8_t v[];
} ivar_list;

typedef struct {
    uint32_t flags;
    uint32_t instanceStart;
    uint32_t instanceSize;
    uint32_t reserved;
    const char *name;
    method_list *baseMethods;
    void *baseProtocols;
    ivar_list *ivars;
    void *weakIvarLayout;
    void *baseProperties;
} class_ro;

typedef struct objc_class {
    struct objc_class *isa;
    struct objc_class *superclass;
    void *cache;
    void *vtable;
    class_ro *ro;
} objc_class;

typedef struct {
    SEL sel;
    void *imp;
} nmethod;

typedef struct {
    id receiver;
    objc_class *current_class;
} objc_super2;

static pthread_mutex_t rt_lock = PTHREAD_MUTEX_INITIALIZER;
static int rt_initialized = 0;

static void write_word(uint32_t *p, uint32_t v) {
    if (macho_in_image(p)) {
        kuKernelCpuUnrestrictedMemcpy(p, &v, 4);
        kuKernelFlushCaches(p, 4);
    } else {
        *p = v;
    }
}

// ---------------------------------------------------------------- selectors

#define SEL_BUCKETS 8192
typedef struct sel_node {
    struct sel_node *next;
    const char *s;
} sel_node;
static sel_node *sel_tab[SEL_BUCKETS];

static uint32_t hash_str(const char *s) {
    uint32_t h = 2166136261u;
    while (*s)
        h = (h ^ (uint8_t)*s++) * 16777619u;
    return h;
}

static SEL sel_intern(const char *s, int copy) {
    if (!s)
        return NULL;
    uint32_t h = hash_str(s) & (SEL_BUCKETS - 1);
    for (sel_node *n = sel_tab[h]; n; n = n->next)
        if (!strcmp(n->s, s))
            return n->s;
    pthread_mutex_lock(&rt_lock);
    for (sel_node *n = sel_tab[h]; n; n = n->next)
        if (!strcmp(n->s, s)) {
            pthread_mutex_unlock(&rt_lock);
            return n->s;
        }
    sel_node *n = malloc(sizeof(*n));
    n->s = copy ? strdup(s) : s;
    n->next = sel_tab[h];
    __sync_synchronize();
    sel_tab[h] = n;
    pthread_mutex_unlock(&rt_lock);
    return n->s;
}

static SEL sel_registerName(const char *s) { return sel_intern(s, 1); }

// ---------------------------------------------------------------- classes

typedef struct {
    objc_class cls, meta;
    class_ro ro, mro;
    nmethod *im, *cm;
} native_class;

#define MAX_CLASSES 1024
static objc_class *classes[MAX_CLASSES];
static int nclasses;

typedef struct ext_list {
    struct ext_list *next;
    objc_class *cls;
    method_list *ml;
} ext_list;
static ext_list *ext_lists;

static class_ro *ro_of(objc_class *c) { return (class_ro *)((uintptr_t)c->ro & ~3u); }
static int is_native(objc_class *c) { return c && (ro_of(c)->flags & RO_NATIVE); }
static int is_meta(objc_class *c) { return c && (ro_of(c)->flags & RO_META); }
static const char *class_getName(objc_class *c) { return c ? ro_of(c)->name : "nil"; }

static objc_class *objc_getClass(const char *name) {
    if (!name)
        return NULL;
    for (int i = 0; i < nclasses; i++)
        if (!strcmp(class_getName(classes[i]), name))
            return classes[i];
    return NULL;
}

static void add_class(objc_class *c) {
    if (nclasses < MAX_CLASSES)
        classes[nclasses++] = c;
    else
        l_error("objc: too many classes");
}

static nmethod *intern_table(const nmethod *t) {
    int n = 0;
    while (t && t[n].sel)
        n++;
    nmethod *c = calloc(n + 1, sizeof(nmethod));
    for (int i = 0; i < n; i++)
        c[i] = (nmethod){sel_registerName(t[i].sel), t[i].imp};
    return c;
}

static objc_class *objc_define(const char *name, const char *super, size_t instance_size, const nmethod *im,
                               const nmethod *cm) {
    objc_class *sup = super ? objc_getClass(super) : NULL;
    if (super && !sup)
        fatal_error("objc_define(%s): missing superclass %s", name, super);
    native_class *n = calloc(1, sizeof(*n));
    n->ro = (class_ro){RO_NATIVE, 4, (uint32_t)instance_size, 0, name, NULL, NULL, NULL, 0, NULL};
    n->mro = (class_ro){RO_NATIVE | RO_META, 20, 20, 0, name, NULL, NULL, NULL, 0, NULL};
    n->im = intern_table(im);
    n->cm = intern_table(cm);
    n->cls = (objc_class){&n->meta, sup, NULL, n->im, &n->ro};
    n->meta = (objc_class){NULL, sup ? sup->isa : &n->cls, NULL, n->cm, &n->mro};
    objc_class *root = &n->cls;
    while (root->superclass)
        root = root->superclass;
    n->meta.isa = root->isa ? root->isa : &n->meta;
    if (sup && instance_size < ro_of(sup)->instanceSize)
        n->ro.instanceSize = ro_of(sup)->instanceSize;
    add_class(&n->cls);
    return &n->cls;
}

static objc_class *object_getClass(id o) { return o ? *(objc_class **)o : NULL; }

static objc_class *auto_class(const char *name) {
    objc_class *c = objc_getClass(name);
    if (c)
        return c;
    const char *super = "NSObject";
    size_t l = strlen(name);
    if (!strncmp(name, "UI", 2)) {
        if (l > 10 && !strcmp(name + l - 10, "Controller"))
            super = objc_getClass("UIViewController") ? "UIViewController" : "NSObject";
        else if (strstr(name, "View") || strstr(name, "Button") || strstr(name, "Label") || strstr(name, "Field") ||
                 strstr(name, "Control") || strstr(name, "Bar"))
            super = objc_getClass("UIView") ? "UIView" : "NSObject";
    }
    l_info("objc: stubbing unimplemented class %s (super %s)", name, super);
    c = objc_define(strdup(name), super, 0, NULL, NULL);
    ro_of(c)->flags |= RO_AUTO;
    return c;
}

// ---------------------------------------------------------------- objects & retain/release

#define HDR_MAGIC 0x4F424A48u
typedef struct {
    uint32_t magic;
    volatile int32_t rc;
    void *ext;
    uint32_t pad;
} objhdr;
#define HDR(o) ((objhdr *)((uint8_t *)(o) - sizeof(objhdr)))

static int has_hdr(id o) {
    uintptr_t a = (uintptr_t)o;
    return a && !(a & 7) && !macho_in_image(o) && HDR(o)->magic == HDR_MAGIC;
}

static id objc_alloc_obj(objc_class *c) {
    if (!c)
        return NULL;
    size_t size = ro_of(c)->instanceSize;
    if (size < 4)
        size = 4;
    objhdr *h = calloc(1, sizeof(objhdr) + size);
    if (!h)
        fatal_error("objc_alloc(%s, %u): out of memory", class_getName(c), (unsigned)size);
    h->magic = HDR_MAGIC;
    h->rc = 1;
    id o = h + 1;
    *(objc_class **)o = c;
    return o;
}

static void *objc_ext(id o, size_t size) {
    if (!has_hdr(o))
        return NULL;
    objhdr *h = HDR(o);
    if (!h->ext)
        h->ext = calloc(1, size);
    return h->ext;
}

static id r_objc_retain(id o) {
    if (has_hdr(o))
        __sync_fetch_and_add(&HDR(o)->rc, 1);
    return o;
}

static uint64_t objc_msgSend(id self, SEL sel, ...);

static void r_objc_release(id o) {
    if (has_hdr(o) && __sync_sub_and_fetch(&HDR(o)->rc, 1) == 0) {
        HDR(o)->rc = -0x40000000;
        objc_msgSend(o, sel_registerName("dealloc"));
    }
}

static id r_objc_autorelease(id o) { return o; }

static int objc_ivar_set(id o, const char *name, id value) {
    for (objc_class *c = object_getClass(o); c && !is_native(c); c = c->superclass) {
        ivar_list *iv = ro_of(c)->ivars;
        for (uint32_t i = 0; iv && i < iv->count; i++) {
            const char *n = *(const char **)((uint8_t *)iv->v + i * iv->entsize + 4);
            int32_t *off = *(int32_t **)((uint8_t *)iv->v + i * iv->entsize);
            if (!strcmp(n, name) || (n[0] == '_' && !strcmp(n + 1, name))) {
                id *slot = (id *)((uint8_t *)o + *off);
                id old = *slot;
                *slot = r_objc_retain(value);
                r_objc_release(old);
                return 1;
            }
        }
    }
    return 0;
}

// ---------------------------------------------------------------- method lookup & dispatch

#define CACHE_SIZE 16384
static struct {
    objc_class *cls;
    SEL sel;
    void *imp;
} mcache[CACHE_SIZE];

static void *find_in(objc_class *c, SEL sel) {
    for (ext_list *e = ext_lists; e; e = e->next)
        if (e->cls == c) {
            uint32_t ent = e->ml->entsize & ~3u;
            for (uint32_t i = 0; i < e->ml->count; i++) {
                SEL *m = (SEL *)((uint8_t *)e->ml->m + i * ent);
                if (*m == sel)
                    return (void *)m[2];
            }
        }
    if (is_native(c)) {
        for (const nmethod *m = (const nmethod *)c->vtable; m && m->sel; m++)
            if (m->sel == sel)
                return m->imp;
        return NULL;
    }
    method_list *ml = ro_of(c)->baseMethods;
    if (ml) {
        uint32_t ent = ml->entsize & ~3u;
        for (uint32_t i = 0; i < ml->count; i++) {
            SEL *m = (SEL *)((uint8_t *)ml->m + i * ent);
            if (*m == sel)
                return (void *)m[2];
        }
    }
    return NULL;
}

static uint32_t nil_imp(id self, SEL sel, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    (void)a; (void)b; (void)c; (void)d;
    return !strncmp(sel, "init", 4) ? (uint32_t)self : 0;
}

static void *lookup(objc_class *cls, SEL sel) {
    if (!cls || !sel)
        return (void *)nil_imp;
    uint32_t h = (((uintptr_t)cls >> 3) ^ ((uintptr_t)sel >> 2) * 2654435761u) & (CACHE_SIZE - 1);
    if (mcache[h].cls == cls && mcache[h].sel == sel)
        return mcache[h].imp;
    void *imp = NULL;
    for (objc_class *c = cls; c && !imp; c = c->superclass)
        imp = find_in(c, sel);
    if (!imp) {
        SEL canon = sel_intern(sel, 1);
        if (canon != sel)
            return lookup(cls, canon);
        static const char *seen[256];
        static int nseen;
        int logged = 0;
        for (int i = 0; i < nseen; i++)
            if (seen[i] == sel) { logged = 1; break; }
        if (!logged) {
            if (nseen < 256) seen[nseen++] = sel;
            l_warn("objc: %c[%s %s] unimplemented", is_meta(cls) ? '+' : '-', class_getName(cls), sel);
        }
        imp = (void *)nil_imp;
    }
    pthread_mutex_lock(&rt_lock);
    mcache[h].cls = cls;
    mcache[h].sel = sel;
    mcache[h].imp = imp;
    pthread_mutex_unlock(&rt_lock);
    return imp;
}

static int objc_responds(id o, const char *sel_name) {
    SEL s = sel_registerName(sel_name);
    for (objc_class *c = object_getClass(o); c; c = c->superclass)
        if (find_in(c, s))
            return 1;
    return 0;
}

static uint64_t call_imp(void *imp, id self, SEL sel, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    if (macho_in_image(imp))
        return call_guest6(imp, (uint32_t)self, (uint32_t)sel, a, b, c, d);
    return ((uint64_t (*)(id, SEL, uint32_t, uint32_t, uint32_t, uint32_t))imp)(self, sel, a, b, c, d);
}

static uint64_t objc_msgSend(id self, SEL sel, ...) {
    if (!self || !sel)
        return 0;
    va_list ap;
    va_start(ap, sel);
    uint32_t a = va_arg(ap, uint32_t);
    uint32_t b = va_arg(ap, uint32_t);
    uint32_t c = va_arg(ap, uint32_t);
    uint32_t d = va_arg(ap, uint32_t);
    va_end(ap);
    void *imp = lookup(object_getClass(self), sel);
    return call_imp(imp, self, sel, a, b, c, d);
}

static void objc_msgSend_stret(void *ret, id self, SEL sel, ...) {
    if (!ret)
        return;
    if (!self || !sel) {
        memset(ret, 0, 16);
        return;
    }
    va_list ap;
    va_start(ap, sel);
    uint32_t a = va_arg(ap, uint32_t);
    uint32_t b = va_arg(ap, uint32_t);
    uint32_t c = va_arg(ap, uint32_t);
    va_end(ap);
    void *imp = lookup(object_getClass(self), sel);
    if (imp == (void *)nil_imp) {
        memset(ret, 0, 16);
        return;
    }
    if (macho_in_image(imp))
        call_guest6(imp, (uint32_t)ret, (uint32_t)self, (uint32_t)sel, a, b, c);
    else
        ((void (*)(void *, id, SEL, uint32_t, uint32_t, uint32_t))imp)(ret, self, sel, a, b, c);
}

static uint32_t objc_msgSendSuper2(objc_super2 *sup, SEL sel, ...) {
    if (!sup || !sup->receiver || !sup->current_class || !sel)
        return 0;
    va_list ap;
    va_start(ap, sel);
    uint32_t a = va_arg(ap, uint32_t);
    uint32_t b = va_arg(ap, uint32_t);
    uint32_t c = va_arg(ap, uint32_t);
    uint32_t d = va_arg(ap, uint32_t);
    va_end(ap);
    void *imp = lookup(sup->current_class->superclass, sel);
    return call_imp(imp, sup->receiver, sel, a, b, c, d);
}

static void objc_msgSendSuper2_stret(void *ret, objc_super2 *sup, SEL sel, ...) {
    if (!ret)
        return;
    if (!sup || !sup->receiver || !sup->current_class || !sel) {
        memset(ret, 0, 16);
        return;
    }
    va_list ap;
    va_start(ap, sel);
    uint32_t a = va_arg(ap, uint32_t);
    uint32_t b = va_arg(ap, uint32_t);
    uint32_t c = va_arg(ap, uint32_t);
    va_end(ap);
    void *imp = lookup(sup->current_class->superclass, sel);
    if (imp == (void *)nil_imp) {
        memset(ret, 0, 16);
        return;
    }
    if (macho_in_image(imp))
        call_guest6(imp, (uint32_t)ret, (uint32_t)sup->receiver, (uint32_t)sel, a, b, c);
    else
        ((void (*)(void *, id, SEL, uint32_t, uint32_t, uint32_t))imp)(ret, sup->receiver, sel, a, b, c);
}

// ---------------------------------------------------------------- NSString

typedef struct {
    void *isa;
    uint32_t flags;
    char *str;
    uint32_t len;
} ns_string;

static ns_string *ns_new(const char *s) {
    static ns_string ring[512];
    static int next;
    ns_string *o = &ring[next++ & 511];
    free(o->str);
    o->isa = objc_getClass("NSString");
    o->str = strdup(s ? s : "");
    o->len = (uint32_t)strlen(o->str);
    o->flags = 0x7C8;
    return o;
}

static const char *ns_cstr(const void *o) {
    if (!o)
        return "";
    const ns_string *s = (const ns_string *)o;
    return s->str ? s->str : "";
}

static uint32_t utf8_next(const unsigned char **p) {
    const unsigned char *s = *p;
    uint32_t c = *s++;
    int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    c &= extra ? 0x3F >> extra : 0xFF;
    while (extra-- && (*s & 0xC0) == 0x80)
        c = (c << 6) | (*s++ & 0x3F);
    *p = s;
    return c;
}

static int utf16_len(const char *s) {
    int n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p;)
        n += utf8_next(&p) > 0xFFFF ? 2 : 1;
    return n;
}

// ---------------------------------------------------------------- fonts (FreeType)

typedef struct {
    uint32_t key;
    int16_t left, top, adv;
    uint16_t w, h;
    uint8_t *bmp;
} glyph;

#define GLYPH_CACHE 4096
static glyph gcache[GLYPH_CACHE];
static FT_Library ft;
static FT_Face faces[4];
static int nfaces = -1;

static void fonts_init(void) {
    static const char *paths[] = {DATA_PATH "font.ttf", "sa0:data/font/pvf/ltn0.pvf",
                                  "sa0:data/font/pvf/kr0.pvf", "sa0:data/font/pvf/jpn0.pvf"};
    nfaces = 0;
    if (FT_Init_FreeType(&ft))
        return l_error("FreeType failed to initialize: font rendering disabled");
    for (int i = 0; i < 4; i++)
        if (!FT_New_Face(ft, paths[i], 0, &faces[nfaces])) {
            l_info("loaded font: %s", paths[i]);
            nfaces++;
        }
    if (!nfaces)
        l_error("no fonts loaded: text rendering disabled");
}

static const glyph *get_glyph(int size, uint32_t cp) {
    static glyph tmp;
    uint32_t key = (uint32_t)size << 24 | (cp & 0xFFFFFF);
    uint32_t h = (key * 2654435761u) % GLYPH_CACHE;
    glyph *g = NULL;
    for (int i = 0; i < 16; i++) {
        glyph *c = &gcache[(h + i) % GLYPH_CACHE];
        if (c->key == key)
            return c;
        if (!c->key) {
            g = c;
            break;
        }
    }
    if (!g) {
        free(tmp.bmp);
        g = &tmp;
    }
    memset(g, 0, sizeof(*g));
    g->key = key;
    if (nfaces < 0)
        fonts_init();
    FT_Face f = NULL;
    for (int i = 0; i < nfaces && !f; i++)
        if (FT_Get_Char_Index(faces[i], cp))
            f = faces[i];
    if (!f) {
        g->adv = cp == ' ' ? size / 3 : size / 2;
        return g;
    }
    FT_Set_Pixel_Sizes(f, 0, size);
    if (FT_Load_Char(f, cp, FT_LOAD_RENDER))
        return g;
    FT_GlyphSlot s = f->glyph;
    g->left = s->bitmap_left;
    g->top = s->bitmap_top;
    g->adv = s->advance.x >> 6;
    g->w = s->bitmap.width;
    g->h = s->bitmap.rows;
    g->bmp = malloc(g->w * g->h + 1);
    for (int y = 0; y < g->h; y++)
        memcpy(g->bmp + y * g->w, s->bitmap.buffer + y * s->bitmap.pitch, g->w);
    return g;
}

static int line_height(int size) { return size == 14 ? 18 : size == 13 ? 16 : size == 11 ? 14 : (size * 5 + 2) / 4; }
static int baseline(int size) { return (line_height(size) - size) / 2 + (size * 4 + 2) / 5; }

static int text_width(int size, const char *s) {
    int w = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p;)
        w += get_glyph(size, utf8_next(&p))->adv;
    return w;
}

// ---------------------------------------------------------------- CoreGraphics / UIFont

typedef struct {
    uint8_t *data;
    int w, h, bpr;
    float gray;
} cg_ctx;

static cg_ctx *cur_ctx;

static cg_ctx *cg_BitmapContextCreate(void *data, int w, int h, int bpc, int bpr, void *cs, int info) {
    (void)bpc; (void)cs; (void)info;
    cg_ctx *c = calloc(1, sizeof(*c));
    *c = (cg_ctx){data, w, h, bpr, 1.0f};
    return c;
}
static void cg_ContextRelease(cg_ctx *c) {
    if (cur_ctx == c)
        cur_ctx = NULL;
    free(c);
}
SOFTFP static void cg_SetGrayFillColor(cg_ctx *c, float gray, float alpha) {
    if (c)
        c->gray = gray * alpha;
}
static void *cg_ColorSpaceCreate(void) { return (void *)1; }
static void cg_noop(void) {}
static void ui_PushContext(cg_ctx *c) { cur_ctx = c; }
static void ui_PopContext(void) { cur_ctx = NULL; }

typedef struct {
    objc_class *isa;
    int size;
} ui_font;

static ui_font *font_of_size(float pt) {
    static ui_font fonts[32];
    int size = (int)pt;
    if (size <= 0)
        size = 14;
    for (int i = 0; i < 32; i++)
        if (!fonts[i].isa || fonts[i].size == size) {
            fonts[i] = (ui_font){objc_getClass("UIFont"), size};
            return &fonts[i];
        }
    return &fonts[31];
}

static void draw_text(cg_ctx *c, const char *s, int x, int y, int size) {
    int pen = x, base = baseline(size);
    uint8_t ink = (uint8_t)(c->gray * 255.0f);
    for (const unsigned char *p = (const unsigned char *)s; *p;) {
        const glyph *g = get_glyph(size, utf8_next(&p));
        for (int gy = 0; gy < g->h; gy++) {
            int row = c->h - 1 - (y + base - g->top + gy);
            if (row < 0 || row >= c->h)
                continue;
            for (int gx = 0; gx < g->w; gx++) {
                int col = pen + g->left + gx;
                if (col < 0 || col >= c->w)
                    continue;
                uint8_t v = g->bmp[gy * g->w + gx] * ink / 255, *d = &c->data[row * c->bpr + col];
                if (v > *d)
                    *d = v;
            }
        }
        pen += g->adv;
    }
}

// ---------------------------------------------------------------- text input (IME)

static int ime_type = -1;
static char ime_utf8[128];
static uint16_t ime_buf[SCE_IME_DIALOG_MAX_TEXT_LENGTH + 1], ime_title[16], ime_initial[1];

static void ime_open(int type) {
    static const char *titles[] = {"Name", "Number"};
    const char *t = titles[type == 1];
    for (int i = 0; (ime_title[i] = t[i]); i++) {}
    SceImeDialogParam p;
    sceImeDialogParamInit(&p);
    p.type = type == 1 ? SCE_IME_TYPE_NUMBER : SCE_IME_TYPE_DEFAULT;
    p.title = ime_title;
    p.maxTextLength = type == 1 ? 4 : 12;
    p.initialText = ime_initial;
    p.inputTextBuffer = ime_buf;
    ime_utf8[0] = 0;
    int r = sceImeDialogInit(&p);
    if (r < 0)
        l_error("sceImeDialogInit = 0x%08X", r);
    ime_type = type;
}

int ime_active(void) { return ime_type >= 0; }

void ime_poll(void) {
    if (ime_type < 0)
        return;
    SceCommonDialogStatus st = sceImeDialogGetStatus();
    if (st == SCE_COMMON_DIALOG_STATUS_RUNNING)
        return;
    if (st == SCE_COMMON_DIALOG_STATUS_FINISHED) {
        SceImeDialogResult res;
        memset(&res, 0, sizeof(res));
        sceImeDialogGetResult(&res);
        if (res.button == SCE_IME_DIALOG_BUTTON_ENTER) {
            size_t n = 0;
            for (int i = 0; ime_buf[i] && n < sizeof(ime_utf8) - 4; i++) {
                uint16_t c = ime_buf[i];
                if (c < 0x80)
                    ime_utf8[n++] = c;
                else if (c < 0x800)
                    n += sprintf(ime_utf8 + n, "%c%c", 0xC0 | c >> 6, 0x80 | (c & 0x3F));
                else
                    n += sprintf(ime_utf8 + n, "%c%c%c", 0xE0 | c >> 12, 0x80 | ((c >> 6) & 0x3F), 0x80 | (c & 0x3F));
            }
            ime_utf8[n] = 0;
        }
        sceImeDialogTerm();
    }
    int type = ime_type;
    ime_type = -1;
    l_info("input text entered (%d): \"%s\"", type, ime_utf8);
    uintptr_t text_close_fn = macho_sym("_Ex_HandleEventTextClose");
    if (text_close_fn)
        call_guest((void *)text_close_fn, type, 0, 0, 0);
}

// ---------------------------------------------------------------- NSTimer & RunLoop

#define MAX_TIMERS 32
typedef struct {
    objc_class *isa;
    id target;
    SEL sel;
    id userInfo;
    uint64_t interval_us;
    uint64_t next_fire_us;
    int repeats;
    int valid;
} ns_timer;

static ns_timer timers[MAX_TIMERS];
static int presented_in_tick = 0;

static uint32_t m_NSTimer_scheduled(id self, SEL _cmd, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    (void)self; (void)_cmd;
    // NSTimeInterval (double) takes a0,a1; target in a2, selector in a3
    union { uint64_t u; double d; } iv = { (uint64_t)a0 | ((uint64_t)a1 << 32) };
    id target = (id)a2;
    SEL sel = (SEL)a3;
    uint64_t us = (iv.d > 0.0) ? (uint64_t)(iv.d * 1000000.0) : 16667ULL;
    if (us < 4000)
        us = 16667;
    for (int i = 0; i < MAX_TIMERS; i++) {
        if (!timers[i].valid) {
            timers[i].isa = objc_getClass("NSTimer");
            timers[i].target = r_objc_retain(target);
            timers[i].sel = sel_intern(sel, 1);
            timers[i].userInfo = NULL;
            timers[i].interval_us = us;
            timers[i].next_fire_us = sceKernelGetProcessTimeWide() + us;
            timers[i].repeats = 1;
            timers[i].valid = 1;
            l_info("NSTimer scheduled: [%s %s] every %u us", class_getName(object_getClass(target)), sel,
                   (unsigned)us);
            return (uint32_t)&timers[i];
        }
    }
    return 0;
}

static uint32_t m_NSTimer_invalidate(id self, SEL _cmd) {
    (void)_cmd;
    ns_timer *t = (ns_timer *)self;
    if (t >= timers && t < timers + MAX_TIMERS)
        t->valid = 0;
    return 0;
}

static uint32_t m_NSTimer_isValid(id self, SEL _cmd) {
    (void)_cmd;
    ns_timer *t = (ns_timer *)self;
    return (t >= timers && t < timers + MAX_TIMERS) ? t->valid : 0;
}

// ---------------------------------------------------------------- Native ObjC classes

static uint32_t m_NSObject_alloc(id self, SEL _cmd) { (void)_cmd; return (uint32_t)objc_alloc_obj((objc_class *)self); }
static uint32_t m_NSObject_new(id self, SEL _cmd) {
    id o = (id)m_NSObject_alloc(self, _cmd);
    return o ? objc_msgSend(o, sel_registerName("init")) : 0;
}
static uint32_t m_NSObject_init(id self, SEL _cmd) { (void)_cmd; return (uint32_t)self; }
static uint32_t m_NSObject_retain(id self, SEL _cmd) { (void)_cmd; return (uint32_t)r_objc_retain(self); }
static uint32_t m_NSObject_release(id self, SEL _cmd) { (void)_cmd; r_objc_release(self); return 0; }
static uint32_t m_NSObject_autorelease(id self, SEL _cmd) { (void)_cmd; return (uint32_t)r_objc_autorelease(self); }
static uint32_t m_NSObject_dealloc(id self, SEL _cmd) {
    (void)_cmd;
    if (has_hdr(self)) {
        objhdr *h = HDR(self);
        h->magic = 0xDEADBEEF;
        free(h->ext);
        free(h);
    }
    return 0;
}
static uint32_t m_NSObject_class(id self, SEL _cmd) { (void)_cmd; return (uint32_t)object_getClass(self); }
static uint32_t m_NSObject_superclass(id self, SEL _cmd) {
    (void)_cmd;
    objc_class *c = object_getClass(self);
    return c ? (uint32_t)c->superclass : 0;
}
static uint32_t m_NSObject_isKindOfClass(id self, SEL _cmd, uint32_t cls) {
    (void)_cmd;
    for (objc_class *k = object_getClass(self); k; k = k->superclass)
        if (k == (objc_class *)cls)
            return 1;
    return 0;
}
static uint32_t m_NSObject_respondsToSelector(id self, SEL _cmd, uint32_t sel) {
    (void)_cmd;
    return objc_responds(self, (SEL)sel);
}
static uint32_t m_NSObject_performSel(id self, SEL _cmd, uint32_t sel, uint32_t obj) {
    (void)_cmd;
    return objc_msgSend(self, (SEL)sel, obj);
}

// NSString methods
static uint32_t m_NSString_withUTF8(id self, SEL _cmd, uint32_t cstr) {
    (void)self; (void)_cmd;
    return (uint32_t)ns_new((const char *)cstr);
}
static uint32_t m_NSString_withFormat(id self, SEL _cmd, uint32_t fmt, uint32_t a1, uint32_t a2, uint32_t a3) {
    (void)self; (void)_cmd;
    char out[1024];
    uint32_t args[3] = {a1, a2, a3};
    snprintf(out, sizeof(out), "%s", ns_cstr((void *)fmt));
    // Basic %s/%d/%@ support when called via 4-arg dispatch
    if (strchr(out, '%')) {
        char buf[1024];
        const char *f = ns_cstr((void *)fmt);
        size_t o = 0;
        int idx = 0;
        for (const char *p = f; *p && o < sizeof(buf) - 1; p++) {
            if (*p == '%' && p[1]) {
                p++;
                if (*p == '%') { buf[o++] = '%'; }
                else if (*p == '@') {
                    const char *s = idx < 3 ? ns_cstr((void *)args[idx++]) : "";
                    o += snprintf(buf + o, sizeof(buf) - o, "%s", s);
                } else if (*p == 's') {
                    const char *s = idx < 3 ? (const char *)args[idx++] : "";
                    o += snprintf(buf + o, sizeof(buf) - o, "%s", s ? s : "(null)");
                } else if (*p == 'd' || *p == 'i') {
                    o += snprintf(buf + o, sizeof(buf) - o, "%d", idx < 3 ? (int)args[idx++] : 0);
                } else if (*p == 'u') {
                    o += snprintf(buf + o, sizeof(buf) - o, "%u", idx < 3 ? (unsigned)args[idx++] : 0u);
                } else if (*p == 'x' || *p == 'X') {
                    o += snprintf(buf + o, sizeof(buf) - o, "%x", idx < 3 ? (unsigned)args[idx++] : 0u);
                } else {
                    buf[o++] = *p;
                }
            } else {
                buf[o++] = *p;
            }
        }
        buf[o] = 0;
        return (uint32_t)ns_new(buf);
    }
    return (uint32_t)ns_new(out);
}
static uint32_t m_NSString_length(id self, SEL _cmd) { (void)_cmd; return utf16_len(ns_cstr(self)); }
static uint32_t m_NSString_UTF8(id self, SEL _cmd) { (void)_cmd; return (uint32_t)ns_cstr(self); }
static uint32_t m_NSString_getCString(id self, SEL _cmd, uint32_t buf, uint32_t max) {
    (void)_cmd;
    if (buf && max)
        snprintf((char *)buf, max, "%s", ns_cstr(self));
    return 1;
}
static uint32_t m_NSString_isEqual(id self, SEL _cmd, uint32_t other) {
    (void)_cmd;
    return !strcmp(ns_cstr(self), ns_cstr((void *)other));
}
static uint32_t m_NSString_append(id self, SEL _cmd, uint32_t other) {
    (void)_cmd;
    char buf[1024];
    snprintf(buf, sizeof(buf), "%s%s", ns_cstr(self), ns_cstr((void *)other));
    return (uint32_t)ns_new(buf);
}
static uint32_t m_NSString_appendPath(id self, SEL _cmd, uint32_t comp) {
    (void)_cmd;
    char buf[1024];
    const char *a = ns_cstr(self), *b = ns_cstr((void *)comp);
    size_t la = strlen(a);
    if (la && a[la - 1] == '/')
        snprintf(buf, sizeof(buf), "%s%s", a, b);
    else
        snprintf(buf, sizeof(buf), "%s/%s", a, b);
    return (uint32_t)ns_new(buf);
}
static void m_NSString_sizeWithFont(float *ret, id self, SEL _cmd, uint32_t font_ptr) {
    (void)_cmd;
    ui_font *f = (ui_font *)font_ptr;
    int size = f ? f->size : 14;
    ret[0] = (float)text_width(size, ns_cstr(self));
    ret[1] = (float)line_height(size);
}
static void m_NSString_drawAtPoint(float *ret, id self, SEL _cmd, uint32_t fx, uint32_t fy, uint32_t font_ptr) {
    (void)_cmd;
    union { uint32_t u; float f; } x = {fx}, y = {fy};
    ui_font *f = (ui_font *)font_ptr;
    int size = f ? f->size : 14;
    if (cur_ctx)
        draw_text(cur_ctx, ns_cstr(self), (int)x.f, (int)y.f, size);
    ret[0] = (float)text_width(size, ns_cstr(self));
    ret[1] = (float)line_height(size);
}

// NSBundle
static id singleton_bundle;
static uint32_t m_NSBundle_main(id self, SEL _cmd) {
    (void)_cmd;
    if (!singleton_bundle)
        singleton_bundle = objc_alloc_obj((objc_class *)self);
    return (uint32_t)singleton_bundle;
}
static uint32_t m_NSBundle_resourcePath(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return (uint32_t)ns_new("/var/mobile/Applications/00000000-0000-0000-0000-000000000000/splitsecond.app");
}
static uint32_t m_NSBundle_pathForResource(id self, SEL _cmd, uint32_t name, uint32_t ext, uint32_t dir) {
    (void)self; (void)_cmd;
    char p[512], vp[512];
    const char *n = ns_cstr((void *)name), *e = ns_cstr((void *)ext), *d = ns_cstr((void *)dir);
    if (d && *d) {
        snprintf(p, sizeof(p), "%s%s/%s%s%s", BUNDLE_PATH, d, n, (e && *e) ? "." : "", e ? e : "");
        snprintf(vp, sizeof(vp), "/var/mobile/Applications/00000000-0000-0000-0000-000000000000/splitsecond.app/%s/%s%s%s", d, n, (e && *e) ? "." : "", e ? e : "");
    } else {
        snprintf(p, sizeof(p), "%s%s%s%s", BUNDLE_PATH, n, (e && *e) ? "." : "", e ? e : "");
        snprintf(vp, sizeof(vp), "/var/mobile/Applications/00000000-0000-0000-0000-000000000000/splitsecond.app/%s%s%s", n, (e && *e) ? "." : "", e ? e : "");
    }
    struct stat st;
    if (stat(p, &st) == 0)
        return (uint32_t)ns_new(vp);
    return 0;
}
static uint32_t m_NSBundle_infoKey(id self, SEL _cmd, uint32_t key) {
    (void)self; (void)_cmd;
    const char *k = ns_cstr((void *)key);
    if (!strcmp(k, "CFBundleVersion") || !strcmp(k, "CFBundleShortVersionString"))
        return (uint32_t)ns_new("1.4.0");
    if (!strcmp(k, "CFBundleIdentifier"))
        return (uint32_t)ns_new("com.disney.splitsecond");
    return 0;
}

// NSNumber
typedef struct {
    objc_class *isa;
    double val;
} ns_number;
static uint32_t m_NSNumber_int(id self, SEL _cmd, uint32_t v) {
    (void)_cmd;
    ns_number *n = objc_alloc_obj((objc_class *)self);
    n->val = (double)(int32_t)v;
    return (uint32_t)n;
}
static uint32_t m_NSNumber_float(id self, SEL _cmd, uint32_t v) {
    (void)_cmd;
    union { uint32_t u; float f; } uv = {v};
    ns_number *n = objc_alloc_obj((objc_class *)self);
    n->val = (double)uv.f;
    return (uint32_t)n;
}
static uint32_t m_NSNumber_intVal(id self, SEL _cmd) { (void)_cmd; return (uint32_t)(int32_t)((ns_number *)self)->val; }
static uint32_t m_NSNumber_floatVal(id self, SEL _cmd) {
    (void)_cmd;
    union { float f; uint32_t u; } uv = {(float)((ns_number *)self)->val};
    return uv.u;
}
static uint32_t m_NSNumber_boolVal(id self, SEL _cmd) { (void)_cmd; return ((ns_number *)self)->val != 0.0; }

// NSArray / NSMutableArray
typedef struct {
    id *items;
    int count, cap;
} ns_array_ext;
static uint32_t m_NSArray_array(id self, SEL _cmd) { return m_NSObject_new(self, _cmd); }
static uint32_t m_NSArray_count(id self, SEL _cmd) {
    (void)_cmd;
    ns_array_ext *e = objc_ext(self, sizeof(*e));
    return e ? (uint32_t)e->count : 0;
}
static uint32_t m_NSArray_objectAt(id self, SEL _cmd, uint32_t idx) {
    (void)_cmd;
    ns_array_ext *e = objc_ext(self, sizeof(*e));
    return (e && (int)idx < e->count) ? (uint32_t)e->items[idx] : 0;
}
static uint32_t m_NSArray_add(id self, SEL _cmd, uint32_t obj) {
    (void)_cmd;
    ns_array_ext *e = objc_ext(self, sizeof(*e));
    if (!e || !obj)
        return 0;
    if (e->count == e->cap) {
        e->cap = e->cap ? e->cap * 2 : 16;
        e->items = realloc(e->items, e->cap * sizeof(id));
    }
    e->items[e->count++] = r_objc_retain((id)obj);
    return 0;
}
static uint32_t m_NSArray_removeAll(id self, SEL _cmd) {
    (void)_cmd;
    ns_array_ext *e = objc_ext(self, sizeof(*e));
    if (e) {
        for (int i = 0; i < e->count; i++)
            r_objc_release(e->items[i]);
        e->count = 0;
    }
    return 0;
}

// NSData / NSMutableData
typedef struct {
    uint8_t *bytes;
    uint32_t len;
} ns_data_ext;
static uint32_t m_NSData_withFile(id self, SEL _cmd, uint32_t path) {
    (void)_cmd;
    char p[512];
    FILE *f = fopen(darwin_path(ns_cstr((void *)path), p, sizeof(p)), "rb");
    if (!f)
        return 0;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    id d = objc_alloc_obj((objc_class *)self);
    ns_data_ext *e = objc_ext(d, sizeof(*e));
    e->bytes = malloc(sz ? sz : 1);
    e->len = (uint32_t)sz;
    if (sz > 0)
        fread(e->bytes, 1, sz, f);
    fclose(f);
    return (uint32_t)d;
}
static uint32_t m_NSData_withBytes(id self, SEL _cmd, uint32_t ptr, uint32_t len) {
    (void)_cmd;
    id d = objc_alloc_obj((objc_class *)self);
    ns_data_ext *e = objc_ext(d, sizeof(*e));
    e->bytes = malloc(len ? len : 1);
    e->len = len;
    if (ptr && len)
        memcpy(e->bytes, (void *)ptr, len);
    return (uint32_t)d;
}
static uint32_t m_NSData_bytes(id self, SEL _cmd) {
    (void)_cmd;
    ns_data_ext *e = objc_ext(self, sizeof(*e));
    return e ? (uint32_t)e->bytes : 0;
}
static uint32_t m_NSData_length(id self, SEL _cmd) {
    (void)_cmd;
    ns_data_ext *e = objc_ext(self, sizeof(*e));
    return e ? e->len : 0;
}

// NSDate / NSCalendar / NSDateComponents
static id singleton_cal;
static uint32_t m_NSCal_current(id self, SEL _cmd) {
    (void)_cmd;
    if (!singleton_cal)
        singleton_cal = objc_alloc_obj((objc_class *)self);
    return (uint32_t)singleton_cal;
}
static uint32_t m_NSDate_year(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    time_t t = time(NULL);
    return (uint32_t)(localtime(&t)->tm_year + 1900);
}
static uint32_t m_NSDate_month(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    time_t t = time(NULL);
    return (uint32_t)(localtime(&t)->tm_mon + 1);
}
static uint32_t m_NSDate_day(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    time_t t = time(NULL);
    return (uint32_t)localtime(&t)->tm_mday;
}

// Singletons: NSUserDefaults, NSLocale, NSNotificationCenter, NSRunLoop, NSFileManager, UIDevice, UIScreen, UIApplication, UIAccelerometer
static id s_defaults, s_locale, s_nc, s_rl, s_fm, s_device, s_screen, s_app, s_accel;
static id app_delegate, app_key_window;

static uint32_t m_singleton_defaults(id self, SEL _cmd) { (void)_cmd; return (uint32_t)(s_defaults ? s_defaults : (s_defaults = objc_alloc_obj((objc_class *)self))); }
static uint32_t m_singleton_locale(id self, SEL _cmd) { (void)_cmd; return (uint32_t)(s_locale ? s_locale : (s_locale = objc_alloc_obj((objc_class *)self))); }
static uint32_t m_singleton_nc(id self, SEL _cmd) { (void)_cmd; return (uint32_t)(s_nc ? s_nc : (s_nc = objc_alloc_obj((objc_class *)self))); }
static uint32_t m_singleton_rl(id self, SEL _cmd) { (void)_cmd; return (uint32_t)(s_rl ? s_rl : (s_rl = objc_alloc_obj((objc_class *)self))); }
static uint32_t m_singleton_fm(id self, SEL _cmd) { (void)_cmd; return (uint32_t)(s_fm ? s_fm : (s_fm = objc_alloc_obj((objc_class *)self))); }
static uint32_t m_singleton_device(id self, SEL _cmd) { (void)_cmd; return (uint32_t)(s_device ? s_device : (s_device = objc_alloc_obj((objc_class *)self))); }
static uint32_t m_singleton_screen(id self, SEL _cmd) { (void)_cmd; return (uint32_t)(s_screen ? s_screen : (s_screen = objc_alloc_obj((objc_class *)self))); }
static uint32_t m_singleton_app(id self, SEL _cmd) { (void)_cmd; return (uint32_t)(s_app ? s_app : (s_app = objc_alloc_obj((objc_class *)self))); }
static uint32_t m_singleton_accel(id self, SEL _cmd) { (void)_cmd; return (uint32_t)(s_accel ? s_accel : (s_accel = objc_alloc_obj((objc_class *)self))); }

static uint32_t m_NSLocale_id(id self, SEL _cmd) { (void)self; (void)_cmd; return (uint32_t)ns_new("en_US"); }
static uint32_t m_NSLocale_preferredLanguages(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    id arr = (id)m_NSArray_array((id)objc_getClass("NSArray"), NULL);
    m_NSArray_add(arr, NULL, (uint32_t)ns_new("en"));
    return (uint32_t)arr;
}
static uint32_t m_NSFileManager_exists(id self, SEL _cmd, uint32_t path, uint32_t is_dir) {
    (void)self; (void)_cmd;
    char p[512];
    struct stat st;
    if (stat(darwin_path(ns_cstr((void *)path), p, sizeof(p)), &st) != 0)
        return 0;
    if (is_dir)
        *(uint8_t *)is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
    return 1;
}
static uint32_t m_NSThread_isMain(id self, SEL _cmd) { (void)self; (void)_cmd; return 1; }

static uint32_t m_UIDevice_model(id self, SEL _cmd) { (void)self; (void)_cmd; return (uint32_t)ns_new("iPhone"); }
static uint32_t m_UIDevice_sysName(id self, SEL _cmd) { (void)self; (void)_cmd; return (uint32_t)ns_new("iPhone OS"); }
static uint32_t m_UIDevice_sysVer(id self, SEL _cmd) { (void)self; (void)_cmd; return (uint32_t)ns_new("4.3"); }
static uint32_t m_UIDevice_uid(id self, SEL _cmd) { (void)self; (void)_cmd; return (uint32_t)ns_new("0000000000000000000000000000000000000000"); }

static void m_UIScreen_bounds(float *ret, id self, SEL _cmd) {
    (void)self; (void)_cmd;
    ret[0] = 0.0f; ret[1] = 0.0f; ret[2] = 320.0f; ret[3] = 480.0f;
}
static uint32_t m_UIScreen_scale(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    union { float f; uint32_t u; } v = {1.0f};
    return v.u;
}

static uint32_t m_UIApplication_delegate(id self, SEL _cmd) { (void)self; (void)_cmd; return (uint32_t)app_delegate; }
static uint32_t m_UIApplication_setDelegate(id self, SEL _cmd, uint32_t d) { (void)self; (void)_cmd; app_delegate = (id)d; return 0; }
static uint32_t m_UIApplication_keyWindow(id self, SEL _cmd) { (void)self; (void)_cmd; return (uint32_t)app_key_window; }
static uint32_t m_UIApplication_statusOrient(id self, SEL _cmd) { (void)self; (void)_cmd; return 3; } // LandscapeRight

// UIView / UIWindow / CALayer / EAGLContext
typedef struct {
    id layer;
} ui_view_ext;

static uint32_t m_UIView_layerClass(id self, SEL _cmd) { (void)self; (void)_cmd; return (uint32_t)objc_getClass("CAEAGLLayer"); }
static uint32_t m_UIView_layer(id self, SEL _cmd) {
    (void)_cmd;
    ui_view_ext *e = objc_ext(self, sizeof(*e));
    if (!e)
        return (uint32_t)objc_alloc_obj(objc_getClass("CAEAGLLayer"));
    if (!e->layer)
        e->layer = objc_alloc_obj(objc_getClass("CAEAGLLayer"));
    return (uint32_t)e->layer;
}
static uint32_t m_UIWindow_makeKey(id self, SEL _cmd) { (void)_cmd; app_key_window = self; return 0; }

typedef struct {
    id view;
} ui_vc_ext;
static uint32_t m_UIVC_view(id self, SEL _cmd) {
    (void)_cmd;
    ui_vc_ext *e = objc_ext(self, sizeof(*e));
    return e ? (uint32_t)e->view : 0;
}
static uint32_t m_UIVC_setView(id self, SEL _cmd, uint32_t v) {
    (void)_cmd;
    ui_vc_ext *e = objc_ext(self, sizeof(*e));
    if (e) e->view = (id)v;
    return 0;
}

static id cur_eagl_ctx;
static uint32_t m_EAGLContext_setCurrent(id self, SEL _cmd, uint32_t ctx) {
    (void)self; (void)_cmd;
    cur_eagl_ctx = (id)ctx;
    return 1;
}
static uint32_t m_EAGLContext_current(id self, SEL _cmd) { (void)self; (void)_cmd; return (uint32_t)cur_eagl_ctx; }
static uint32_t m_EAGLContext_renderStorage(id self, SEL _cmd, uint32_t target, uint32_t drawable) {
    (void)self; (void)_cmd; (void)target; (void)drawable;
    return 1;
}
static uint32_t m_EAGLContext_present(id self, SEL _cmd, uint32_t target) {
    (void)self; (void)_cmd; (void)target;
    gles_present();
    presented_in_tick = 1;
    return 1;
}

static uint32_t m_UIFont_system(id self, SEL _cmd, uint32_t pt) {
    (void)self; (void)_cmd;
    union { uint32_t u; float f; } v = {pt};
    return (uint32_t)font_of_size(v.f);
}

static uint32_t m_textInputOpen(id self, SEL _cmd, uint32_t t) { (void)self; (void)_cmd; ime_open((int)t); return 0; }
static uint32_t m_textInputGetUTF8(id self, SEL _cmd) { (void)self; (void)_cmd; return (uint32_t)ime_utf8; }
static uint32_t m_textInputGetLen(id self, SEL _cmd) { (void)self; (void)_cmd; return utf16_len(ime_utf8); }

static uint32_t m_ret1(id self, SEL _cmd) { (void)self; (void)_cmd; return 1; }

// ---------------------------------------------------------------- Class registration

static const nmethod nm_NSObject_inst[] = {
    {"init", m_NSObject_init}, {"retain", m_NSObject_retain}, {"release", m_NSObject_release},
    {"autorelease", m_NSObject_autorelease}, {"dealloc", m_NSObject_dealloc}, {"class", m_NSObject_class},
    {"superclass", m_NSObject_superclass}, {"isKindOfClass:", m_NSObject_isKindOfClass},
    {"respondsToSelector:", m_NSObject_respondsToSelector}, {"conformsToProtocol:", m_ret1},
    {"performSelector:", m_NSObject_performSel}, {"performSelector:withObject:", m_NSObject_performSel},
    {"self", m_NSObject_init}, {"copy", m_NSObject_retain}, {"mutableCopy", m_NSObject_retain},
    {"textInputOpen:", m_textInputOpen}, {"textInputGetUTF8", m_textInputGetUTF8}, {"textInputGetLength", m_textInputGetLen},
    {NULL, NULL}
};
static const nmethod nm_NSObject_cls[] = {
    {"alloc", m_NSObject_alloc}, {"allocWithZone:", m_NSObject_alloc}, {"new", m_NSObject_new},
    {"class", m_NSObject_init}, {NULL, NULL}
};
static const nmethod nm_NSString_inst[] = {
    {"initWithUTF8String:", m_NSString_withUTF8}, {"initWithCString:encoding:", m_NSString_withUTF8},
    {"length", m_NSString_length}, {"UTF8String", m_NSString_UTF8}, {"cStringUsingEncoding:", m_NSString_UTF8},
    {"cString", m_NSString_UTF8}, {"getCString:maxLength:encoding:", m_NSString_getCString},
    {"isEqualToString:", m_NSString_isEqual}, {"isEqual:", m_NSString_isEqual},
    {"stringByAppendingString:", m_NSString_append}, {"stringByAppendingPathComponent:", m_NSString_appendPath},
    {"sizeWithFont:", m_NSString_sizeWithFont}, {"drawAtPoint:withFont:", m_NSString_drawAtPoint},
    {NULL, NULL}
};
static const nmethod nm_NSString_cls[] = {
    {"stringWithUTF8String:", m_NSString_withUTF8}, {"stringWithCString:encoding:", m_NSString_withUTF8},
    {"stringWithFormat:", m_NSString_withFormat}, {"stringWithString:", m_NSObject_init},
    {NULL, NULL}
};
static const nmethod nm_NSBundle_inst[] = {
    {"resourcePath", m_NSBundle_resourcePath}, {"bundlePath", m_NSBundle_resourcePath},
    {"pathForResource:ofType:", m_NSBundle_pathForResource},
    {"pathForResource:ofType:inDirectory:", m_NSBundle_pathForResource},
    {"objectForInfoDictionaryKey:", m_NSBundle_infoKey}, {NULL, NULL}
};
static const nmethod nm_NSBundle_cls[] = { {"mainBundle", m_NSBundle_main}, {NULL, NULL} };
static const nmethod nm_NSNumber_inst[] = {
    {"intValue", m_NSNumber_intVal}, {"integerValue", m_NSNumber_intVal},
    {"floatValue", m_NSNumber_floatVal}, {"boolValue", m_NSNumber_boolVal}, {NULL, NULL}
};
static const nmethod nm_NSNumber_cls[] = {
    {"numberWithInt:", m_NSNumber_int}, {"numberWithInteger:", m_NSNumber_int},
    {"numberWithBool:", m_NSNumber_int}, {"numberWithFloat:", m_NSNumber_float}, {NULL, NULL}
};
static const nmethod nm_NSArray_inst[] = {
    {"count", m_NSArray_count}, {"objectAtIndex:", m_NSArray_objectAt},
    {"addObject:", m_NSArray_add}, {"removeAllObjects", m_NSArray_removeAll}, {NULL, NULL}
};
static const nmethod nm_NSArray_cls[] = { {"array", m_NSArray_array}, {NULL, NULL} };

typedef struct {
    objc_class *isa;
    id items[SCE_TOUCH_MAX_REPORT];
    int count;
} ns_set;

typedef struct {
    unsigned long state;
    id *itemsPtr;
    unsigned long *mutationsPtr;
    unsigned long extra[5];
} ns_fast_enum_state;

static unsigned long s_set_mutations = 1;
static uint32_t m_NSSet_count(id self, SEL _cmd) {
    (void)_cmd;
    return (uint32_t)((ns_set *)self)->count;
}
static uint32_t m_NSSet_anyObject(id self, SEL _cmd) {
    (void)_cmd;
    ns_set *s = (ns_set *)self;
    return s->count > 0 ? (uint32_t)s->items[0] : 0;
}
static uint32_t m_NSSet_allObjects(id self, SEL _cmd) {
    (void)_cmd;
    ns_set *s = (ns_set *)self;
    id arr = (id)m_NSArray_array((id)objc_getClass("NSArray"), NULL);
    for (int i = 0; i < s->count; i++)
        m_NSArray_add(arr, NULL, (uint32_t)s->items[i]);
    return (uint32_t)arr;
}
static uint32_t m_NSSet_countByEnum(id self, SEL _cmd, uint32_t st_addr, uint32_t stackbuf, uint32_t len) {
    (void)_cmd; (void)stackbuf; (void)len;
    ns_fast_enum_state *st = (ns_fast_enum_state *)st_addr;
    if (!st || st->state != 0) return 0;
    ns_set *s = (ns_set *)self;
    st->state = 1;
    st->itemsPtr = s->items;
    st->mutationsPtr = &s_set_mutations;
    return (uint32_t)s->count;
}
static const nmethod nm_NSSet_inst[] = {
    {"count", m_NSSet_count}, {"anyObject", m_NSSet_anyObject},
    {"allObjects", m_NSSet_allObjects},
    {"countByEnumeratingWithState:objects:count:", m_NSSet_countByEnum},
    {NULL, NULL}
};

typedef struct {
    objc_class *isa;
    float x, y;
    float prev_x, prev_y;
    int tap_count;
    int phase;
    int touch_id;
    id view;
} ui_touch;

static void m_UITouch_loc(float *ret, id self, SEL _cmd, id view) {
    (void)_cmd; (void)view;
    ui_touch *t = (ui_touch *)self;
    ret[0] = t->x;
    ret[1] = t->y;
}
static void m_UITouch_prevLoc(float *ret, id self, SEL _cmd, id view) {
    (void)_cmd; (void)view;
    ui_touch *t = (ui_touch *)self;
    ret[0] = t->prev_x;
    ret[1] = t->prev_y;
}
static uint32_t m_UITouch_tapCount(id self, SEL _cmd) {
    (void)_cmd;
    ui_touch *t = (ui_touch *)self;
    return (uint32_t)(t->tap_count > 0 ? t->tap_count : 1);
}
static uint32_t m_UITouch_phase(id self, SEL _cmd) {
    (void)_cmd;
    return (uint32_t)((ui_touch *)self)->phase;
}
static uint32_t m_UITouch_view(id self, SEL _cmd) {
    (void)_cmd;
    return (uint32_t)((ui_touch *)self)->view;
}
static const nmethod nm_UITouch_inst[] = {
    {"locationInView:", m_UITouch_loc},
    {"previousLocationInView:", m_UITouch_prevLoc},
    {"tapCount", m_UITouch_tapCount},
    {"phase", m_UITouch_phase},
    {"view", m_UITouch_view},
    {NULL, NULL}
};

typedef struct {
    objc_class *isa;
    id all_touches;
} ui_event;

static uint32_t m_UIEvent_allTouches(id self, SEL _cmd) {
    (void)_cmd;
    return (uint32_t)((ui_event *)self)->all_touches;
}
static uint32_t m_UIEvent_touchesForView(id self, SEL _cmd, id view) {
    (void)_cmd; (void)view;
    return (uint32_t)((ui_event *)self)->all_touches;
}
static const nmethod nm_UIEvent_inst[] = {
    {"allTouches", m_UIEvent_allTouches},
    {"touchesForView:", m_UIEvent_touchesForView},
    {NULL, NULL}
};
static const nmethod nm_NSData_inst[] = { {"bytes", m_NSData_bytes}, {"mutableBytes", m_NSData_bytes}, {"length", m_NSData_length}, {NULL, NULL} };
static const nmethod nm_NSData_cls[] = {
    {"dataWithContentsOfFile:", m_NSData_withFile}, {"dataWithBytes:length:", m_NSData_withBytes}, {NULL, NULL}
};
static const nmethod nm_NSTimer_inst[] = { {"invalidate", m_NSTimer_invalidate}, {"isValid", m_NSTimer_isValid}, {NULL, NULL} };
static const nmethod nm_NSTimer_cls[] = {
    {"scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:", m_NSTimer_scheduled},
    {"timerWithTimeInterval:target:selector:userInfo:repeats:", m_NSTimer_scheduled},
    {NULL, NULL}
};
static const nmethod nm_NSCal_cls[] = { {"currentCalendar", m_NSCal_current}, {NULL, NULL} };
static const nmethod nm_NSDate_cls[] = { {"date", m_NSCal_current}, {NULL, NULL} };
static const nmethod nm_NSDate_inst[] = { {"year", m_NSDate_year}, {"month", m_NSDate_month}, {"day", m_NSDate_day}, {NULL, NULL} };
static const nmethod nm_NSUserDefaults_cls[] = { {"standardUserDefaults", m_singleton_defaults}, {NULL, NULL} };
static const nmethod nm_NSLocale_cls[] = { {"currentLocale", m_singleton_locale}, {"preferredLanguages", m_NSLocale_preferredLanguages}, {NULL, NULL} };
static const nmethod nm_NSLocale_inst[] = { {"localeIdentifier", m_NSLocale_id}, {NULL, NULL} };
static id g_MPMovie_DidFinish, g_MPMovie_Preload, g_MPMovie_StateChange;

typedef struct {
    objc_class *isa;
    id name;
    id object;
} ns_notif;

static uint32_t m_NSNotif_name(id self, SEL _cmd) { (void)_cmd; return (uint32_t)((ns_notif *)self)->name; }
static uint32_t m_NSNotif_obj(id self, SEL _cmd) { (void)_cmd; return (uint32_t)((ns_notif *)self)->object; }
static uint32_t m_NSNotif_userInfo(id self, SEL _cmd) { (void)_cmd; (void)self; return 0; }
static const nmethod nm_NSNotification_inst[] = {
    {"name", m_NSNotif_name}, {"object", m_NSNotif_obj}, {"userInfo", m_NSNotif_userInfo}, {NULL, NULL}
};

#define MAX_NOTIF_OBS 64
typedef struct {
    id observer;
    SEL sel;
    id name;
    id object;
    int valid;
} notif_obs;
static notif_obs notif_observers[MAX_NOTIF_OBS];

static void post_notification(id name, id object) {
    const char *nstr = name ? ns_cstr(name) : NULL;
    ns_notif notif = {objc_getClass("NSNotification"), name, object};
    for (int i = 0; i < MAX_NOTIF_OBS; i++) {
        notif_obs *o = &notif_observers[i];
        if (!o->valid) continue;
        if (o->name && nstr) {
            const char *ostr = ns_cstr(o->name);
            if (!ostr || strcmp(ostr, nstr) != 0) continue;
        }
        if (o->object && object && o->object != object) continue;
        objc_msgSend(o->observer, o->sel, (uint32_t)&notif);
    }
}

static uint32_t m_NC_addObs(id self, SEL _cmd, uint32_t obs, uint32_t sel, uint32_t name, uint32_t obj) {
    (void)self; (void)_cmd;
    if (!obs || !sel) return 0;
    for (int i = 0; i < MAX_NOTIF_OBS; i++) {
        if (!notif_observers[i].valid) {
            notif_observers[i].observer = (id)obs;
            notif_observers[i].sel = (SEL)sel;
            notif_observers[i].name = (id)name;
            notif_observers[i].object = (id)obj;
            notif_observers[i].valid = 1;
            break;
        }
    }
    return 0;
}
static uint32_t m_NC_remObs(id self, SEL _cmd, uint32_t obs) {
    (void)self; (void)_cmd;
    for (int i = 0; i < MAX_NOTIF_OBS; i++)
        if (notif_observers[i].valid && notif_observers[i].observer == (id)obs)
            notif_observers[i].valid = 0;
    return 0;
}
static uint32_t m_NC_remObsNameObj(id self, SEL _cmd, uint32_t obs, uint32_t name, uint32_t obj) {
    (void)self; (void)_cmd; (void)obj;
    const char *nstr = name ? ns_cstr((id)name) : NULL;
    for (int i = 0; i < MAX_NOTIF_OBS; i++) {
        if (!notif_observers[i].valid || notif_observers[i].observer != (id)obs) continue;
        if (nstr && notif_observers[i].name && strcmp(ns_cstr(notif_observers[i].name), nstr) != 0) continue;
        notif_observers[i].valid = 0;
    }
    return 0;
}
static uint32_t m_NC_post(id self, SEL _cmd, uint32_t name, uint32_t obj) {
    (void)self; (void)_cmd;
    post_notification((id)name, (id)obj);
    return 0;
}
static const nmethod nm_NSNotificationCenter_inst[] = {
    {"addObserver:selector:name:object:", m_NC_addObs},
    {"removeObserver:", m_NC_remObs},
    {"removeObserver:name:object:", m_NC_remObsNameObj},
    {"postNotificationName:object:", m_NC_post},
    {NULL, NULL}
};

typedef struct {
    objc_class *isa;
    id path;
} ns_url;

static uint32_t m_NSURL_fileURL(id self, SEL _cmd, uint32_t path) {
    (void)_cmd;
    ns_url *u = (ns_url *)objc_alloc_obj((objc_class *)self);
    if (u) u->path = (id)path;
    return (uint32_t)u;
}
static uint32_t m_NSURL_fileURLDir(id self, SEL _cmd, uint32_t path, uint32_t isDir) {
    (void)isDir;
    return m_NSURL_fileURL(self, _cmd, path);
}
static uint32_t m_NSURL_path(id self, SEL _cmd) {
    (void)_cmd;
    return (uint32_t)((ns_url *)self)->path;
}
static const nmethod nm_NSURL_cls[] = {
    {"fileURLWithPath:", m_NSURL_fileURL},
    {"fileURLWithPath:isDirectory:", m_NSURL_fileURLDir},
    {"URLWithString:", m_NSURL_fileURL},
    {NULL, NULL}
};
static const nmethod nm_NSURL_inst[] = {
    {"path", m_NSURL_path}, {"absoluteString", m_NSURL_path}, {NULL, NULL}
};

static int movie_finish_pending = 0;
static id movie_finish_player = NULL;

static uint32_t m_MPMovie_initURL(id self, SEL _cmd, uint32_t url) {
    (void)_cmd; (void)url;
    return (uint32_t)self;
}
static uint32_t m_MPMovie_moviePlayer(id self, SEL _cmd) {
    (void)_cmd;
    return (uint32_t)self;
}
static uint32_t m_MPMovie_play(id self, SEL _cmd) {
    (void)_cmd;
    l_info("MPMoviePlayer: auto-finishing video playback");
    movie_finish_pending = 1;
    movie_finish_player = self;
    return 0;
}
static uint32_t m_UIVC_presentMovie(id self, SEL _cmd, uint32_t vc) {
    (void)self; (void)_cmd;
    l_info("UIViewController: presentMoviePlayerViewControllerAnimated -> auto-finish");
    movie_finish_pending = 1;
    movie_finish_player = (id)vc;
    return 0;
}
static const nmethod nm_MPMovie_inst[] = {
    {"initWithContentURL:", m_MPMovie_initURL},
    {"moviePlayer", m_MPMovie_moviePlayer},
    {"play", m_MPMovie_play},
    {"stop", m_NSObject_init},
    {"prepareToPlay", m_NSObject_init},
    {NULL, NULL}
};

static const nmethod nm_NSNotificationCenter_cls[] = { {"defaultCenter", m_singleton_nc}, {NULL, NULL} };
static const nmethod nm_NSRunLoop_cls[] = { {"currentRunLoop", m_singleton_rl}, {"mainRunLoop", m_singleton_rl}, {NULL, NULL} };
static const nmethod nm_NSFileManager_cls[] = { {"defaultManager", m_singleton_fm}, {NULL, NULL} };
static const nmethod nm_NSFileManager_inst[] = {
    {"fileExistsAtPath:", m_NSFileManager_exists}, {"fileExistsAtPath:isDirectory:", m_NSFileManager_exists}, {NULL, NULL}
};
static const nmethod nm_NSThread_cls[] = { {"isMainThread", m_NSThread_isMain}, {NULL, NULL} };
static const nmethod nm_UIDevice_cls[] = { {"currentDevice", m_singleton_device}, {NULL, NULL} };
static const nmethod nm_UIDevice_inst[] = {
    {"model", m_UIDevice_model}, {"systemName", m_UIDevice_sysName},
    {"systemVersion", m_UIDevice_sysVer}, {"uniqueIdentifier", m_UIDevice_uid},
    {"isMultitaskingSupported", m_ret1}, {NULL, NULL}
};
static const nmethod nm_UIScreen_cls[] = { {"mainScreen", m_singleton_screen}, {NULL, NULL} };
static const nmethod nm_UIScreen_inst[] = {
    {"bounds", m_UIScreen_bounds}, {"applicationFrame", m_UIScreen_bounds}, {"scale", m_UIScreen_scale}, {NULL, NULL}
};
static const nmethod nm_UIApplication_cls[] = { {"sharedApplication", m_singleton_app}, {NULL, NULL} };
static const nmethod nm_UIApplication_inst[] = {
    {"delegate", m_UIApplication_delegate}, {"setDelegate:", m_UIApplication_setDelegate},
    {"keyWindow", m_UIApplication_keyWindow}, {"statusBarOrientation", m_UIApplication_statusOrient}, {NULL, NULL}
};
static const nmethod nm_UIView_cls[] = { {"layerClass", m_UIView_layerClass}, {NULL, NULL} };
static const nmethod nm_UIView_inst[] = {
    {"bounds", m_UIScreen_bounds}, {"frame", m_UIScreen_bounds}, {"layer", m_UIView_layer},
    {"contentScaleFactor", m_UIScreen_scale}, {NULL, NULL}
};
static const nmethod nm_UIWindow_inst[] = { {"makeKeyAndVisible", m_UIWindow_makeKey}, {"makeKeyWindow", m_UIWindow_makeKey}, {NULL, NULL} };
static const nmethod nm_UIVC_inst[] = {
    {"view", m_UIVC_view}, {"setView:", m_UIVC_setView},
    {"presentMoviePlayerViewControllerAnimated:", m_UIVC_presentMovie},
    {"dismissMoviePlayerViewControllerAnimated", m_NSObject_init},
    {NULL, NULL}
};
static const nmethod nm_CALayer_inst[] = { {"bounds", m_UIScreen_bounds}, {"contentsScale", m_UIScreen_scale}, {NULL, NULL} };
static const nmethod nm_EAGLContext_cls[] = { {"setCurrentContext:", m_EAGLContext_setCurrent}, {"currentContext", m_EAGLContext_current}, {NULL, NULL} };
static const nmethod nm_EAGLContext_inst[] = {
    {"renderbufferStorage:fromDrawable:", m_EAGLContext_renderStorage},
    {"presentRenderbuffer:", m_EAGLContext_present}, {NULL, NULL}
};
static id accel_delegate = NULL;
static uint32_t m_UIAccel_setDelegate(id self, SEL _cmd, uint32_t d) { (void)self; (void)_cmd; accel_delegate = (id)d; return 0; }
static uint32_t m_UIAccel_delegate(id self, SEL _cmd) { (void)self; (void)_cmd; return (uint32_t)accel_delegate; }
static uint32_t m_UIAccel_setInterval(id self, SEL _cmd, uint32_t lo, uint32_t hi) { (void)self; (void)_cmd; (void)lo; (void)hi; return 0; }
static const nmethod nm_UIAccelerometer_inst[] = {
    {"setDelegate:", m_UIAccel_setDelegate},
    {"delegate", m_UIAccel_delegate},
    {"setUpdateInterval:", m_UIAccel_setInterval},
    {NULL, NULL}
};
static const nmethod nm_UIAccelerometer_cls[] = { {"sharedAccelerometer", m_singleton_accel}, {NULL, NULL} };

typedef struct {
    objc_class *isa;
    double x, y, z;
} ui_acceleration;
static uint64_t m_UIAccel_x(id self, SEL _cmd) { (void)_cmd; union { double d; uint64_t u; } v = { ((ui_acceleration *)self)->x }; return v.u; }
static uint64_t m_UIAccel_y(id self, SEL _cmd) { (void)_cmd; union { double d; uint64_t u; } v = { ((ui_acceleration *)self)->y }; return v.u; }
static uint64_t m_UIAccel_z(id self, SEL _cmd) { (void)_cmd; union { double d; uint64_t u; } v = { ((ui_acceleration *)self)->z }; return v.u; }
static const nmethod nm_UIAcceleration_inst[] = {
    {"x", m_UIAccel_x}, {"y", m_UIAccel_y}, {"z", m_UIAccel_z}, {NULL, NULL}
};
static const nmethod nm_UIFont_cls[] = {
    {"systemFontOfSize:", m_UIFont_system}, {"boldSystemFontOfSize:", m_UIFont_system},
    {"fontWithName:size:", m_UIFont_system}, {NULL, NULL}
};

void objc_init(void) {
    if (rt_initialized)
        return;
    rt_initialized = 1;
    objc_define("NSObject", NULL, 4, nm_NSObject_inst, nm_NSObject_cls);
    objc_define("NSAutoreleasePool", "NSObject", 4, NULL, NULL);
    objc_define("NSString", "NSObject", sizeof(ns_string), nm_NSString_inst, nm_NSString_cls);
    objc_define("NSMutableString", "NSString", sizeof(ns_string), NULL, NULL);
    objc_define("NSConstantString", "NSString", sizeof(ns_string), NULL, NULL);
    objc_define("NSBundle", "NSObject", 4, nm_NSBundle_inst, nm_NSBundle_cls);
    objc_define("NSNumber", "NSObject", sizeof(ns_number), nm_NSNumber_inst, nm_NSNumber_cls);
    objc_define("NSArray", "NSObject", 4, nm_NSArray_inst, nm_NSArray_cls);
    objc_define("NSMutableArray", "NSArray", 4, NULL, NULL);
    objc_define("NSSet", "NSObject", sizeof(ns_set), nm_NSSet_inst, NULL);
    objc_define("NSMutableSet", "NSSet", sizeof(ns_set), NULL, NULL);
    objc_define("UITouch", "NSObject", sizeof(ui_touch), nm_UITouch_inst, NULL);
    objc_define("UIEvent", "NSObject", sizeof(ui_event), nm_UIEvent_inst, NULL);
    objc_define("NSDictionary", "NSObject", 4, NULL, NULL);
    objc_define("NSMutableDictionary", "NSDictionary", 4, NULL, NULL);
    objc_define("NSData", "NSObject", 4, nm_NSData_inst, nm_NSData_cls);
    objc_define("NSMutableData", "NSData", 4, NULL, NULL);
    objc_define("NSURL", "NSObject", sizeof(ns_url), nm_NSURL_inst, nm_NSURL_cls);
    objc_define("NSTimer", "NSObject", sizeof(ns_timer), nm_NSTimer_inst, nm_NSTimer_cls);
    objc_define("NSCalendar", "NSObject", 4, NULL, nm_NSCal_cls);
    objc_define("NSDate", "NSObject", 4, nm_NSDate_inst, nm_NSDate_cls);
    objc_define("NSDateComponents", "NSObject", 4, nm_NSDate_inst, NULL);
    objc_define("NSUserDefaults", "NSObject", 4, NULL, nm_NSUserDefaults_cls);
    objc_define("NSLocale", "NSObject", 4, nm_NSLocale_inst, nm_NSLocale_cls);
    objc_define("NSNotification", "NSObject", sizeof(ns_notif), nm_NSNotification_inst, NULL);
    objc_define("NSNotificationCenter", "NSObject", 4, nm_NSNotificationCenter_inst, nm_NSNotificationCenter_cls);
    objc_define("MPMoviePlayerController", "NSObject", 4, nm_MPMovie_inst, NULL);
    g_MPMovie_DidFinish = ns_new("MPMoviePlayerPlaybackDidFinishNotification");
    g_MPMovie_Preload = ns_new("MPMoviePlayerContentPreloadDidFinishNotification");
    g_MPMovie_StateChange = ns_new("MPMoviePlayerPlaybackStateDidChangeNotification");
    objc_define("NSRunLoop", "NSObject", 4, NULL, nm_NSRunLoop_cls);
    objc_define("NSFileManager", "NSObject", 4, nm_NSFileManager_inst, nm_NSFileManager_cls);
    objc_define("NSThread", "NSObject", 4, NULL, nm_NSThread_cls);
    objc_define("NSLock", "NSObject", 4, NULL, NULL);
    objc_define("UIResponder", "NSObject", 4, NULL, NULL);
    objc_define("UIDevice", "NSObject", 4, nm_UIDevice_inst, nm_UIDevice_cls);
    objc_define("UIScreen", "NSObject", 4, nm_UIScreen_inst, nm_UIScreen_cls);
    objc_define("UIApplication", "UIResponder", 4, nm_UIApplication_inst, nm_UIApplication_cls);
    objc_define("UIView", "UIResponder", 4, nm_UIView_inst, nm_UIView_cls);
    objc_define("UIWindow", "UIView", 4, nm_UIWindow_inst, NULL);
    objc_define("UIViewController", "UIResponder", 4, nm_UIVC_inst, NULL);
    objc_define("MPMoviePlayerViewController", "UIViewController", 4, nm_MPMovie_inst, NULL);
    objc_define("CALayer", "NSObject", 4, nm_CALayer_inst, NULL);
    objc_define("CAEAGLLayer", "CALayer", 4, NULL, NULL);
    objc_define("EAGLContext", "NSObject", 4, nm_EAGLContext_inst, nm_EAGLContext_cls);
    objc_define("UIAccelerometer", "NSObject", 4, nm_UIAccelerometer_inst, nm_UIAccelerometer_cls);
    objc_define("UIAcceleration", "NSObject", sizeof(ui_acceleration), nm_UIAcceleration_inst, NULL);
    objc_define("UIFont", "NSObject", sizeof(ui_font), NULL, nm_UIFont_cls);
    l_info("objc: initialized %d native classes", nclasses);
}

const import_entry *objc_class_import(const char *name) {
    static import_entry e;
    objc_init();
    if (!strcmp(name, "___CFConstantStringClassReference")) {
        e = (import_entry){name, (uintptr_t)objc_getClass("NSConstantString"), 1};
        return &e;
    }
    if (!strncmp(name, "_OBJC_CLASS_$_", 14)) {
        e = (import_entry){name, (uintptr_t)auto_class(name + 14), 1};
        return &e;
    }
    if (!strncmp(name, "_OBJC_METACLASS_$_", 18)) {
        e = (import_entry){name, (uintptr_t)auto_class(name + 18)->isa, 1};
        return &e;
    }
    return NULL;
}

static void intern_mlist(method_list *ml) {
    if (!ml)
        return;
    uint32_t ent = ml->entsize & ~3u;
    for (uint32_t i = 0; i < ml->count; i++) {
        uint32_t *m = (uint32_t *)((uint8_t *)ml->m + i * ent);
        uintptr_t raw_name = macho_fix_ptr(m[0]);
        if (raw_name != m[0])
            write_word(&m[0], (uint32_t)raw_name);
        uintptr_t raw_types = macho_fix_ptr(m[1]);
        if (raw_types != m[1])
            write_word(&m[1], (uint32_t)raw_types);
        uintptr_t raw_imp = macho_fix_ptr(m[2]);
        if (raw_imp != m[2])
            write_word(&m[2], (uint32_t)raw_imp);
        SEL c = sel_intern((SEL)raw_name, 0);
        if (c != (SEL)raw_name)
            write_word(&m[0], (uint32_t)c);
    }
}

static void fix_ro(class_ro *ro) {
    if (!ro)
        return;
    uintptr_t nm = macho_fix_ptr((uintptr_t)ro->name);
    if (nm != (uintptr_t)ro->name)
        write_word((uint32_t *)&ro->name, (uint32_t)nm);
    uintptr_t bm = macho_fix_ptr((uintptr_t)ro->baseMethods);
    if (bm != (uintptr_t)ro->baseMethods)
        write_word((uint32_t *)&ro->baseMethods, (uint32_t)bm);
    uintptr_t iv = macho_fix_ptr((uintptr_t)ro->ivars);
    if (iv != (uintptr_t)ro->ivars)
        write_word((uint32_t *)&ro->ivars, (uint32_t)iv);
    if (ro->ivars) {
        ivar_list *ivl = ro->ivars;
        for (uint32_t i = 0; i < ivl->count; i++) {
            uint32_t *v = (uint32_t *)(ivl->v + i * ivl->entsize);
            uintptr_t p0 = macho_fix_ptr(v[0]);
            if (p0 != v[0]) write_word(&v[0], (uint32_t)p0);
            uintptr_t p1 = macho_fix_ptr(v[1]);
            if (p1 != v[1]) write_word(&v[1], (uint32_t)p1);
        }
    }
}

void objc_init_image(void) {
    objc_init();
    uint32_t a, s;
    int ncls = 0, ncat = 0, nsel = 0, ncf = 0;

    if (macho_section(NULL, "__objc_classlist", &a, &s)) {
        for (uint32_t i = 0; i < s / 4; i++, ncls++) {
            uint32_t *slot = (uint32_t *)a + i;
            objc_class *c = (objc_class *)macho_fix_ptr(*slot);
            if ((uint32_t)c != *slot)
                write_word(slot, (uint32_t)c);
            if (!c) continue;
            uintptr_t isa = macho_fix_ptr((uintptr_t)c->isa);
            if (isa != (uintptr_t)c->isa)
                write_word((uint32_t *)&c->isa, (uint32_t)isa);
            uintptr_t sup = macho_fix_ptr((uintptr_t)c->superclass);
            if (sup != (uintptr_t)c->superclass)
                write_word((uint32_t *)&c->superclass, (uint32_t)sup);
            uintptr_t ro_raw = (uintptr_t)c->ro;
            uintptr_t ro_fixed = macho_fix_ptr(ro_raw & ~3u) | (ro_raw & 3u);
            if (ro_fixed != ro_raw)
                write_word((uint32_t *)&c->ro, (uint32_t)ro_fixed);
            class_ro *ro = ro_of(c);
            fix_ro(ro);
            intern_mlist(ro->baseMethods);
            if (c->isa) {
                uintptr_t misa = macho_fix_ptr((uintptr_t)c->isa->isa);
                if (misa != (uintptr_t)c->isa->isa)
                    write_word((uint32_t *)&c->isa->isa, (uint32_t)misa);
                uintptr_t msup = macho_fix_ptr((uintptr_t)c->isa->superclass);
                if (msup != (uintptr_t)c->isa->superclass)
                    write_word((uint32_t *)&c->isa->superclass, (uint32_t)msup);
                if (!c->isa->isa) {
                    objc_class *nso = objc_getClass("NSObject");
                    if (nso) write_word((uint32_t *)&c->isa->isa, (uint32_t)nso->isa);
                }
                uintptr_t mro_raw = (uintptr_t)c->isa->ro;
                uintptr_t mro_fixed = macho_fix_ptr(mro_raw & ~3u) | (mro_raw & 3u);
                if (mro_fixed != mro_raw)
                    write_word((uint32_t *)&c->isa->ro, (uint32_t)mro_fixed);
                class_ro *mro = ro_of(c->isa);
                fix_ro(mro);
                intern_mlist(mro->baseMethods);
            }
            add_class(c);
        }
    }
    if (macho_section(NULL, "__objc_selrefs", &a, &s)) {
        for (uint32_t i = 0; i < s / 4; i++, nsel++) {
            SEL orig = (SEL)macho_fix_ptr(((uint32_t *)a)[i]);
            if (orig)
                write_word((uint32_t *)a + i, (uint32_t)sel_intern(orig, 0));
        }
    }
    if (macho_section(NULL, "__objc_catlist", &a, &s)) {
        for (uint32_t i = 0; i < s / 4; i++, ncat++) {
            uint32_t *cat = (uint32_t *)macho_fix_ptr(((uint32_t *)a)[i]);
            if (!cat) continue;
            objc_class *cls = (objc_class *)macho_fix_ptr(cat[1]);
            for (int k = 0; k < 2; k++) {
                method_list *ml = (method_list *)macho_fix_ptr(cat[2 + k]);
                if (!ml || !cls) continue;
                intern_mlist(ml);
                ext_list *e = malloc(sizeof(*e));
                *e = (ext_list){ext_lists, k ? cls->isa : cls, ml};
                ext_lists = e;
            }
        }
    }
    if (macho_section(NULL, "__cfstring", &a, &s)) {
        objc_class *cfcls = objc_getClass("NSConstantString");
        for (uint32_t i = 0; i < s / 16; i++, ncf++) {
            uint32_t *cfs = (uint32_t *)(a + i * 16);
            if (!cfs[0])
                cfs[0] = (uint32_t)cfcls;
            uintptr_t sptr = macho_fix_ptr(cfs[2]);
            if (sptr != cfs[2])
                cfs[2] = (uint32_t)sptr;
        }
    }
    l_info("objc: image init -> %d guest classes, %d categories, %d selrefs, %d cfstrings (%d total classes)",
           ncls, ncat, nsel, ncf, nclasses);
}

// ---------------------------------------------------------------- UIApplicationMain

int objc_ui_application_main(int argc, char *argv[], void *principal, void *delegate) {
    (void)argc; (void)argv; (void)principal;
    objc_init();

    id app = (id)objc_msgSend((id)objc_getClass("UIApplication"), sel_registerName("sharedApplication"));
    const char *del_name = delegate ? ns_cstr(delegate) : NULL;
    objc_class *del_cls = (del_name && *del_name) ? objc_getClass(del_name) : NULL;
    if (!del_cls)
        del_cls = objc_getClass("ScrollDemoAppDelegate");
    if (!del_cls) {
        for (int i = 0; i < nclasses; i++) {
            const char *n = class_getName(classes[i]);
            size_t l = strlen(n);
            if (l > 11 && !strcmp(n + l - 11, "AppDelegate")) {
                del_cls = classes[i];
                break;
            }
        }
    }

    id gl = NULL;
    if (del_cls) {
        id del = (id)objc_msgSend((id)del_cls, sel_registerName("alloc"));
        del = (id)objc_msgSend(del, sel_registerName("init"));
        objc_msgSend(app, sel_registerName("setDelegate:"), (uint32_t)del);

        id win = (id)objc_msgSend((id)objc_getClass("UIWindow"), sel_registerName("alloc"));
        win = (id)objc_msgSend(win, sel_registerName("init"));
        app_key_window = win;
        if (objc_responds(del, "setWindow:"))
            objc_msgSend(del, sel_registerName("setWindow:"), (uint32_t)win);
        else
            objc_ivar_set(del, "window", win);

        objc_class *gl_cls = objc_getClass("EAGLView");
        if (gl_cls) {
            gl = (id)objc_msgSend((id)gl_cls, sel_registerName("alloc"));
            if (objc_responds(gl, "initWithCoder:"))
                gl = (id)objc_msgSend(gl, sel_registerName("initWithCoder:"), 0);
            else
                gl = (id)objc_msgSend(gl, sel_registerName("init"));
            if (!gl)
                gl = (id)objc_msgSend((id)gl_cls, sel_registerName("alloc"));
            if (objc_responds(del, "setGlView:"))
                objc_msgSend(del, sel_registerName("setGlView:"), (uint32_t)gl);
            else
                objc_ivar_set(del, "glView", gl);
        }

        objc_class *vc_cls = objc_getClass("ViewController");
        if (vc_cls) {
            id vc = (id)objc_msgSend((id)vc_cls, sel_registerName("alloc"));
            vc = (id)objc_msgSend(vc, sel_registerName("init"));
            if (gl)
                objc_msgSend(vc, sel_registerName("setView:"), (uint32_t)gl);
            if (objc_responds(del, "setViewController:"))
                objc_msgSend(del, sel_registerName("setViewController:"), (uint32_t)vc);
            else
                objc_ivar_set(del, "viewController", vc);
        }

        l_info("UIApplicationMain: launching %s (del=%p gl=%p)", class_getName(del_cls), del, gl);
        if (!del) l_warn("UIApplicationMain: failed to alloc/init %s", class_getName(del_cls));
        if (objc_responds(del, "applicationDidFinishLaunching:")) {
            l_info("UIApplicationMain: calling applicationDidFinishLaunching:");
            objc_msgSend(del, sel_registerName("applicationDidFinishLaunching:"), (uint32_t)app);
        } else if (objc_responds(del, "application:didFinishLaunchingWithOptions:")) {
            l_info("UIApplicationMain: calling application:didFinishLaunchingWithOptions:");
            objc_msgSend(del, sel_registerName("application:didFinishLaunchingWithOptions:"), (uint32_t)app, 0);
        }

        if (objc_responds(del, "applicationDidBecomeActive:")) {
            l_info("UIApplicationMain: calling applicationDidBecomeActive:");
            objc_msgSend(del, sel_registerName("applicationDidBecomeActive:"), (uint32_t)app);
        }
    } else {
        l_warn("UIApplicationMain: no AppDelegate class found");
    }

    static ui_touch active_touches[SCE_TOUCH_MAX_REPORT];
    static int active_count = 0;
    objc_class *set_cls = objc_getClass("NSSet");
    objc_class *touch_cls = objc_getClass("UITouch");
    objc_class *evt_cls = objc_getClass("UIEvent");

    uint64_t last_present = sceKernelGetProcessTimeWide();
    objc_class *accel_cls = objc_getClass("UIAcceleration");
    SEL accel_sel = sel_registerName("accelerometer:didAccelerate:");
    for (;;) {
        input_poll();
        ime_poll();
        patch_frame();
        presented_in_tick = 0;

        if (accel_delegate && objc_responds(accel_delegate, "accelerometer:didAccelerate:")) {
            ui_acceleration acc;
            acc.isa = accel_cls;
            input_get_accel(&acc.x, &acc.y, &acc.z);
            objc_msgSend(accel_delegate, accel_sel, (uint32_t)s_accel, (uint32_t)&acc);
        }

        if (movie_finish_pending) {
            id p = movie_finish_player;
            movie_finish_pending = 0;
            movie_finish_player = NULL;
            post_notification(g_MPMovie_DidFinish, p);
        }

        if (gl && (touch_count > 0 || active_count > 0)) {
            ns_set began_set = {set_cls, {0}, 0};
            ns_set moved_set = {set_cls, {0}, 0};
            ns_set ended_set = {set_cls, {0}, 0};
            ns_set all_set = {set_cls, {0}, 0};
            ui_touch next_touches[SCE_TOUCH_MAX_REPORT];
            int next_count = 0;

            for (int i = 0; i < touch_count && next_count < SCE_TOUCH_MAX_REPORT; i++) {
                int tid = touches[i].id;
                float nx = (float)touches[i].gx;
                float ny = (float)touches[i].gy;
                int prev_idx = -1;
                for (int j = 0; j < active_count; j++) {
                    if (active_touches[j].touch_id == tid) { prev_idx = j; break; }
                }
                ui_touch *ut = &next_touches[next_count++];
                ut->isa = touch_cls;
                ut->x = nx;
                ut->y = ny;
                ut->tap_count = 1;
                ut->touch_id = tid;
                ut->view = gl;
                if (prev_idx < 0) {
                    ut->prev_x = nx;
                    ut->prev_y = ny;
                    ut->phase = 0; // UITouchPhaseBegan
                    began_set.items[began_set.count++] = (id)ut;
                } else {
                    ut->prev_x = active_touches[prev_idx].x;
                    ut->prev_y = active_touches[prev_idx].y;
                    ut->phase = 1; // UITouchPhaseMoved
                    if (ut->prev_x != nx || ut->prev_y != ny)
                        moved_set.items[moved_set.count++] = (id)ut;
                }
                all_set.items[all_set.count++] = (id)ut;
            }
            for (int j = 0; j < active_count; j++) {
                int still = 0;
                for (int i = 0; i < next_count; i++) {
                    if (next_touches[i].touch_id == active_touches[j].touch_id) { still = 1; break; }
                }
                if (!still) {
                    active_touches[j].phase = 3; // UITouchPhaseEnded
                    ended_set.items[ended_set.count++] = (id)&active_touches[j];
                    if (all_set.count < SCE_TOUCH_MAX_REPORT)
                        all_set.items[all_set.count++] = (id)&active_touches[j];
                }
            }
            ui_event evt = {evt_cls, (id)&all_set};
            if (began_set.count > 0 && objc_responds(gl, "touchesBegan:withEvent:"))
                objc_msgSend(gl, sel_registerName("touchesBegan:withEvent:"), (uint32_t)&began_set, (uint32_t)&evt);
            if (moved_set.count > 0 && objc_responds(gl, "touchesMoved:withEvent:"))
                objc_msgSend(gl, sel_registerName("touchesMoved:withEvent:"), (uint32_t)&moved_set, (uint32_t)&evt);
            if (ended_set.count > 0 && objc_responds(gl, "touchesEnded:withEvent:"))
                objc_msgSend(gl, sel_registerName("touchesEnded:withEvent:"), (uint32_t)&ended_set, (uint32_t)&evt);

            memcpy(active_touches, next_touches, (size_t)next_count * sizeof(ui_touch));
            active_count = next_count;
            for (int i = 0; i < active_count; i++) {
                // Re-point items in case a future frame uses active_touches directly
                active_touches[i].isa = touch_cls;
            }
        }

        uint64_t now = sceKernelGetProcessTimeWide();
        for (int i = 0; i < MAX_TIMERS; i++) {
            ns_timer *t = &timers[i];
            if (t->valid && now >= t->next_fire_us) {
                if (t->repeats)
                    t->next_fire_us = now + t->interval_us;
                else
                    t->valid = 0;
                objc_msgSend(t->target, t->sel, (uint32_t)t);
            }
        }

        if (!presented_in_tick && (now - last_present) >= 16667ULL) {
            gles_present();
            last_present = now;
        } else if (presented_in_tick) {
            last_present = now;
        }
        sceKernelDelayThread(4000);
    }
    return 0;
}

// ---------------------------------------------------------------- C runtime exports

static void r_objc_setProperty(id self, SEL _cmd, int32_t offset, id val, int atomic, int copy) {
    (void)_cmd; (void)atomic;
    id *slot = (id *)((uint8_t *)self + offset);
    id old = *slot;
    *slot = copy ? (id)objc_msgSend(val, sel_registerName("copy")) : r_objc_retain(val);
    r_objc_release(old);
}
static id r_objc_getProperty(id self, SEL _cmd, int32_t offset, int atomic) {
    (void)_cmd; (void)atomic;
    return *(id *)((uint8_t *)self + offset);
}
static void r_objc_copyStruct(void *dst, const void *src, int32_t size, int atomic, int strong) {
    (void)atomic; (void)strong;
    memcpy(dst, src, size);
}
static void r_noop(void) {}
static id r_objc_begin_catch(void *exc) { (void)exc; return NULL; }
static void r_objc_exception_throw(id e) { (void)e; fatal_error("objc_exception_throw (guest ObjC exception)"); }
static const char *r_sel_getName(SEL s) { return s ? s : ""; }

static uint8_t empty_cache[16], empty_vtable[64], ehtype_id[16];

static id f_NSSearchPathForDirectoriesInDomains(int directory, int domainMask, int expandTilde) {
    (void)domainMask; (void)expandTilde;
    id arr = (id)m_NSArray_array((id)objc_getClass("NSArray"), NULL);
    const char *path = NULL;
    if (directory == 9) { // NSDocumentDirectory
        mkdir(DOCS_PATH, 0777);
        path = "/var/mobile/Applications/00000000-0000-0000-0000-000000000000/Documents";
    } else if (directory == 13) { // NSCachesDirectory
        mkdir(DATA_PATH "cache", 0777);
        path = "/var/mobile/Applications/00000000-0000-0000-0000-000000000000/Library/Caches";
    } else {
        path = "/var/mobile/Applications/00000000-0000-0000-0000-000000000000";
    }
    m_NSArray_add(arr, NULL, (uint32_t)ns_new(path));
    return arr;
}
static id f_NSHomeDirectory(void) { return ns_new("/var/mobile/Applications/00000000-0000-0000-0000-000000000000"); }

const import_entry objc_imports[] = {
    {"_NSSearchPathForDirectoriesInDomains", (uintptr_t)f_NSSearchPathForDirectoriesInDomains, 0},
    {"_NSHomeDirectory", (uintptr_t)f_NSHomeDirectory, 0},
    {"_objc_msgSend", (uintptr_t)objc_msgSend, 0},
    {"_objc_msgSend_stret", (uintptr_t)objc_msgSend_stret, 0},
    {"_objc_msgSendSuper2", (uintptr_t)objc_msgSendSuper2, 0},
    {"_objc_msgSendSuper2_stret", (uintptr_t)objc_msgSendSuper2_stret, 0},
    {"_objc_msgSend_fpret", (uintptr_t)objc_msgSend, 0},
    {"_objc_setProperty", (uintptr_t)r_objc_setProperty, 0},
    {"_objc_getProperty", (uintptr_t)r_objc_getProperty, 0},
    {"_objc_copyStruct", (uintptr_t)r_objc_copyStruct, 0},
    {"_objc_enumerationMutation", (uintptr_t)r_noop, 0},
    {"_objc_sync_enter", (uintptr_t)r_noop, 0},
    {"_objc_sync_exit", (uintptr_t)r_noop, 0},
    {"_objc_begin_catch", (uintptr_t)r_objc_begin_catch, 0},
    {"_objc_end_catch", (uintptr_t)r_noop, 0},
    {"_objc_exception_throw", (uintptr_t)r_objc_exception_throw, 0},
    {"_objc_exception_rethrow", (uintptr_t)r_objc_exception_throw, 0},
    {"_objc_getClass", (uintptr_t)objc_getClass, 0},
    {"_objc_lookUpClass", (uintptr_t)objc_getClass, 0},
    {"_sel_registerName", (uintptr_t)sel_registerName, 0},
    {"_sel_getUid", (uintptr_t)sel_registerName, 0},
    {"_sel_getName", (uintptr_t)r_sel_getName, 0},
    {"_class_getName", (uintptr_t)class_getName, 0},
    {"_object_getClass", (uintptr_t)object_getClass, 0},
    {"_objc_retain", (uintptr_t)r_objc_retain, 0},
    {"_objc_release", (uintptr_t)r_objc_release, 0},
    {"_objc_autorelease", (uintptr_t)r_objc_autorelease, 0},
    {"___objc_personality_v0", (uintptr_t)r_noop, 0},
    {"__objc_empty_cache", (uintptr_t)empty_cache, 1},
    {"__objc_empty_vtable", (uintptr_t)empty_vtable, 1},
    {"_OBJC_EHTYPE_id", (uintptr_t)ehtype_id, 1},
    {"_MPMoviePlayerPlaybackDidFinishNotification", (uintptr_t)&g_MPMovie_DidFinish, 1},
    {"_MPMoviePlayerContentPreloadDidFinishNotification", (uintptr_t)&g_MPMovie_Preload, 1},
    {"_MPMoviePlayerPlaybackStateDidChangeNotification", (uintptr_t)&g_MPMovie_StateChange, 1},
    {"_CGBitmapContextCreate", (uintptr_t)cg_BitmapContextCreate, 0},
    {"_CGContextRelease", (uintptr_t)cg_ContextRelease, 0},
    {"_CGContextSetGrayFillColor", (uintptr_t)cg_SetGrayFillColor, 0},
    {"_CGContextSetTextDrawingMode", (uintptr_t)cg_noop, 0},
    {"_CGColorSpaceCreateDeviceGray", (uintptr_t)cg_ColorSpaceCreate, 0},
    {"_CGColorSpaceCreateDeviceRGB", (uintptr_t)cg_ColorSpaceCreate, 0},
    {"_CGColorSpaceRelease", (uintptr_t)cg_noop, 0},
    {"_UIGraphicsPushContext", (uintptr_t)ui_PushContext, 0},
    {"_UIGraphicsPopContext", (uintptr_t)ui_PopContext, 0},
};
const int objc_imports_count = sizeof(objc_imports) / sizeof(objc_imports[0]);
