/* shellui_overlay.c — PUI overlay for "Now Playing" in SceShellUI.
 *
 * Built as a normal ELF (not freestanding).  Mono symbols are declared extern
 * and resolved by the ELF loader at load time against ShellUI's libmonosgen.
 *
 * Key differences from v1 (which crashed):
 *   - Not freestanding: proper linking, ABI, stack alignment
 *   - mono_object_unbox for value types (UIColor, UIFont) — PrefBar pattern
 *   - mono_gchandle_new to pin GC objects
 *   - mono_domain_get() for active domain (not just root)
 *   - Full DLL paths for assembly open
 *   - Stage tracking for diagnostics
 *
 * Build:
 *   prospero-clang -target x86_64-sie-ps5 -fPIC -O2 -nostartfiles \
 *       -Wl,-e,_start -o shellui_overlay.elf shellui_overlay.c -lkernel_sys
 */
#include "shellui_overlay.h"
#include <stdint.h>

/* ---------- Mono extern declarations (resolved by ELF loader via NID) --- */
extern MonoDomain  *mono_get_root_domain(void);
extern MonoDomain  *mono_domain_get(void);
extern void        *mono_thread_attach(MonoDomain *);
extern MonoAssembly*mono_domain_assembly_open(MonoDomain *, const char *);
extern MonoImage   *mono_assembly_get_image(MonoAssembly *);
extern MonoClass   *mono_class_from_name(MonoImage *, const char *, const char *);
extern MonoMethod  *mono_class_get_method_from_name(MonoClass *, const char *, int);
extern MonoProperty*mono_class_get_property_from_name(MonoClass *, const char *);
extern MonoMethod  *mono_property_get_get_method(MonoProperty *);
extern MonoMethod  *mono_property_get_set_method(MonoProperty *);
extern MonoObject  *mono_runtime_invoke(MonoMethod *, void *, void **, MonoObject **);
extern MonoString  *mono_string_new(MonoDomain *, const char *);
extern MonoObject  *mono_object_new(MonoDomain *, MonoClass *);
extern void         mono_runtime_object_init(MonoObject *);
extern void        *mono_object_unbox(MonoObject *);
extern void        *mono_compile_method(MonoMethod *);
extern uint32_t     mono_gchandle_new(MonoObject *, int);
extern MonoObject  *mono_gchandle_get_target(uint32_t);
extern void         mono_gchandle_free(uint32_t);

extern int usleep(unsigned);

/* ---------- minimal string helpers ---------- */
static int ol_strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}
static void ol_memcpy(void *d, const void *s, unsigned long n) {
    unsigned char *dp = d; const unsigned char *sp = s; while (n--) *dp++ = *sp++;
}
static void ol_memset(void *d, int c, unsigned long n) {
    unsigned char *p = d; while (n--) *p++ = (unsigned char)c;
}

/* ---------- property helpers (PrefBar pattern) ---------- */

static void set_prop_direct_float(MonoClass *cls, MonoObject *obj,
                                  const char *name, float val) {
    MonoProperty *p = mono_class_get_property_from_name(cls, name);
    if (!p) return;
    MonoMethod *m = mono_property_get_set_method(p);
    if (!m) return;
    void *fn = mono_compile_method(m);
    if (fn) ((void(*)(MonoObject*, float))fn)(obj, val);
}

static void set_prop_direct_int(MonoClass *cls, MonoObject *obj,
                                const char *name, int val) {
    MonoProperty *p = mono_class_get_property_from_name(cls, name);
    if (!p) return;
    MonoMethod *m = mono_property_get_set_method(p);
    if (!m) return;
    void *fn = mono_compile_method(m);
    if (fn) ((void(*)(MonoObject*, int))fn)(obj, val);
}

static void set_prop_direct_str(MonoClass *cls, MonoObject *obj,
                                const char *name, MonoString *val) {
    MonoProperty *p = mono_class_get_property_from_name(cls, name);
    if (!p) return;
    MonoMethod *m = mono_property_get_set_method(p);
    if (!m) return;
    void *fn = mono_compile_method(m);
    if (fn) ((void(*)(MonoObject*, MonoString*))fn)(obj, val);
}

static void set_prop_object(MonoClass *cls, MonoObject *obj,
                            const char *name, MonoObject *val) {
    MonoProperty *p = mono_class_get_property_from_name(cls, name);
    if (!p) return;
    MonoMethod *m = mono_property_get_set_method(p);
    if (!m) return;
    void *args[1] = { val };
    mono_runtime_invoke(m, obj, args, 0);
}

/* ---------- UIColor (value type — must unbox before ctor) ---------- */
static MonoObject *make_color(MonoDomain *dom, MonoImage *pui,
                              float r, float g, float b, float al) {
    MonoClass *cls = mono_class_from_name(pui, "Sce.PlayStation.PUI", "UIColor");
    if (!cls) return 0;
    MonoObject *boxed = mono_object_new(dom, cls);
    if (!boxed) return 0;
    void *real = mono_object_unbox(boxed);
    MonoMethod *ctor = mono_class_get_method_from_name(cls, ".ctor", 4);
    if (!ctor || !real) return 0;
    void *fn = mono_compile_method(ctor);
    if (!fn) return 0;
    ((void(*)(void*, float, float, float, float))fn)(real, r, g, b, al);
    return (MonoObject *)real;
}

/* ---------- UIFont (value type — must unbox before ctor) ---------- */
static MonoObject *make_font(MonoDomain *dom, MonoImage *pui, int size) {
    MonoClass *cls = mono_class_from_name(pui, "Sce.PlayStation.PUI.UI2", "UIFont");
    if (!cls) return 0;
    MonoObject *boxed = mono_object_new(dom, cls);
    if (!boxed) return 0;
    void *real = mono_object_unbox(boxed);
    MonoMethod *ctor = mono_class_get_method_from_name(cls, ".ctor", 3);
    if (!ctor || !real) return 0;
    void *fn = mono_compile_method(ctor);
    if (!fn) return 0;
    ((void(*)(void*, int, int, int))fn)(real, size, 0, 0);
    return (MonoObject *)real;
}

/* ---------- overlay thread entry ---------- */
void *overlay_main(void *arg) {
    struct overlay_args *a = (struct overlay_args *)arg;

    a->stage = 1;
    usleep(500000);

    MonoDomain *dom = mono_get_root_domain();
    if (!dom) { a->stage = -1; return 0; }
    mono_thread_attach(dom);
    a->stage = 2;

    MonoImage *pui = 0;
    for (int i = 0; i < 20 && !pui; i++) {
        MonoDomain *ad = mono_domain_get();
        if (!ad) ad = dom;
        MonoAssembly *as = mono_domain_assembly_open(ad,
            "/system_ex/common_ex/lib/Sce.PlayStation.PUI.dll");
        if (as) pui = mono_assembly_get_image(as);
        if (!pui) usleep(500000);
    }
    if (!pui) { a->stage = -2; return 0; }
    a->stage = 3;

    MonoImage *appsys = 0;
    for (int i = 0; i < 20 && !appsys; i++) {
        MonoDomain *ad = mono_domain_get();
        if (!ad) ad = dom;
        MonoAssembly *as = mono_domain_assembly_open(ad,
            "/system_ex/common_ex/lib/Sce.Vsh.ShellUI.AppSystem.dll");
        if (as) appsys = mono_assembly_get_image(as);
        if (!appsys) usleep(500000);
    }
    if (!appsys) { a->stage = -3; return 0; }
    a->stage = 4;

    MonoClass *layer_cls = mono_class_from_name(appsys,
        "Sce.Vsh.ShellUI.AppSystem", "LayerManager");
    MonoClass *scene_cls = mono_class_from_name(pui,
        "Sce.PlayStation.PUI.UI2", "Scene");
    MonoClass *widget_cls = mono_class_from_name(pui,
        "Sce.PlayStation.PUI.UI2", "Widget");
    MonoClass *panel_cls = mono_class_from_name(pui,
        "Sce.PlayStation.PUI.UI2", "Panel");
    MonoClass *label_cls = mono_class_from_name(pui,
        "Sce.PlayStation.PUI.UI2", "Label");
    if (!layer_cls || !scene_cls || !widget_cls || !panel_cls || !label_cls) {
        a->stage = -4; return 0;
    }
    a->stage = 5;

    MonoMethod *find_scene = mono_class_get_method_from_name(
        layer_cls, "FindContainerSceneByPath", 1);
    MonoProperty *root_prop = mono_class_get_property_from_name(
        scene_cls, "RootWidget");
    MonoMethod *get_root = root_prop ? mono_property_get_get_method(root_prop) : 0;
    MonoMethod *append = mono_class_get_method_from_name(
        widget_cls, "AppendChild", 1);
    MonoMethod *find_child = mono_class_get_method_from_name(
        widget_cls, "FindChildByName", 1);
    MonoMethod *remove_child = mono_class_get_method_from_name(
        widget_cls, "RemoveChild", 1);
    if (!find_scene || !get_root || !append) {
        a->stage = -5; return 0;
    }
    a->stage = 6;

    uint32_t panel_handle = 0;
    uint32_t label_handle = 0;
    uint32_t hdr_handle = 0;
    uint32_t menu_panel_handle = 0;
    uint32_t menu_label_handle = 0;
    int created = 0;
    char prev_text[64];
    ol_memset(prev_text, 0, sizeof prev_text);
    char prev_menu[512];
    ol_memset(prev_menu, 0, sizeof prev_menu);
    int prev_menu_vis = 0;
    uint32_t last_hb = 0;
    int stale_count = 0;
    int hidden_by_timeout = 0;

    a->stage = 10;

    while (!a->quit) {
        MonoDomain *ad = mono_domain_get();
        if (!ad) ad = dom;

        /* create widget once when Game scene appears */
        if (!created) {
            MonoString *game_str = mono_string_new(ad, "Game");
            void *sc_args[1] = { game_str };
            MonoObject *exc = 0;
            MonoObject *scene = mono_runtime_invoke(find_scene, 0, sc_args, &exc);

            if (scene) {
                void *fn_root = mono_compile_method(get_root);
                MonoObject *root = fn_root
                    ? ((MonoObject*(*)(MonoObject*))fn_root)(scene) : 0;

                if (root) {
                    /* remove stale widgets from previous injection */
                    if (find_child && remove_child) {
                        const char *old_names[] = {"vi_np_bg", "vi_menu_bg"};
                        for (int i = 0; i < 2; i++) {
                            MonoString *ns = mono_string_new(ad, old_names[i]);
                            void *fa[1] = { ns };
                            MonoObject *old = mono_runtime_invoke(find_child, root, fa, 0);
                            if (old) {
                                void *ra[1] = { old };
                                mono_runtime_invoke(remove_child, root, ra, 0);
                            }
                        }
                    }

                    /* top-center badge */
                    MonoObject *pnl = mono_object_new(ad, panel_cls);
                    if (pnl) {
                        mono_runtime_object_init(pnl);
                        set_prop_direct_str(panel_cls, pnl, "Name",
                                            mono_string_new(ad, "vi_np_bg"));
                        set_prop_direct_float(panel_cls, pnl, "X", 660.0f);
                        set_prop_direct_float(panel_cls, pnl, "Y", 16.0f);
                        set_prop_direct_float(panel_cls, pnl, "Width", 600.0f);
                        set_prop_direct_float(panel_cls, pnl, "Height", 46.0f);

                        MonoObject *bg = make_color(ad, pui,
                            0.0f, 0.0f, 0.0f, 0.75f);
                        if (bg) set_prop_object(panel_cls, pnl, "BackgroundColor", bg);

                        set_prop_direct_int(panel_cls, pnl, "Visible", 0);
                        set_prop_direct_int(panel_cls, pnl, "PositionType", 1);

                        void *pnl_args[1] = { pnl };
                        mono_runtime_invoke(append, root, pnl_args, 0);
                        panel_handle = mono_gchandle_new(pnl, 0);

                        /* "LIVE" header — small dim green, centered */
                        MonoObject *hdr = mono_object_new(ad, label_cls);
                        if (hdr) {
                            mono_runtime_object_init(hdr);
                            MonoObject *hfont = make_font(ad, pui, 10);
                            MonoObject *hcolor = make_color(ad, pui,
                                0.29f, 0.87f, 0.5f, 0.6f);
                            set_prop_direct_str(label_cls, hdr, "Name",
                                mono_string_new(ad, "vi_np_hdr"));
                            set_prop_direct_float(label_cls, hdr, "X", 0.0f);
                            set_prop_direct_float(label_cls, hdr, "Y", 4.0f);
                            set_prop_direct_float(label_cls, hdr, "Width", 600.0f);
                            set_prop_direct_int(label_cls, hdr,
                                "HorizontalAlignment", 1);
                            set_prop_direct_int(label_cls, hdr, "NumberOfLines", 1);
                            if (hfont) set_prop_object(label_cls, hdr, "Font", hfont);
                            if (hcolor) set_prop_object(label_cls, hdr,
                                "TextColor", hcolor);
                            set_prop_direct_str(label_cls, hdr, "Text",
                                mono_string_new(ad, "LIVE"));
                            void *h_args[1] = { hdr };
                            mono_runtime_invoke(append, pnl, h_args, 0);
                            hdr_handle = mono_gchandle_new(hdr, 0);
                        }

                        /* station name — white, centered */
                        MonoObject *lbl = mono_object_new(ad, label_cls);
                        if (lbl) {
                            mono_runtime_object_init(lbl);
                            MonoObject *font = make_font(ad, pui, 16);
                            MonoObject *color = make_color(ad, pui,
                                1.0f, 1.0f, 1.0f, 0.95f);
                            set_prop_direct_str(label_cls, lbl, "Name",
                                mono_string_new(ad, "vi_np_lbl"));
                            set_prop_direct_float(label_cls, lbl, "X", 0.0f);
                            set_prop_direct_float(label_cls, lbl, "Y", 20.0f);
                            set_prop_direct_float(label_cls, lbl, "Width", 600.0f);
                            set_prop_direct_int(label_cls, lbl,
                                "HorizontalAlignment", 1);
                            set_prop_direct_int(label_cls, lbl, "NumberOfLines", 1);
                            set_prop_direct_int(label_cls, lbl,
                                "FitHeightToText", 1);
                            if (font) set_prop_object(label_cls, lbl, "Font", font);
                            if (color) set_prop_object(label_cls, lbl,
                                "TextColor", color);
                            set_prop_direct_str(label_cls, lbl, "Text",
                                mono_string_new(ad, ""));
                            void *lbl_args[1] = { lbl };
                            mono_runtime_invoke(append, pnl, lbl_args, 0);
                            label_handle = mono_gchandle_new(lbl, 0);
                        }
                    }

                    /* menu panel — centered, larger, more opaque */
                    MonoObject *mpnl = mono_object_new(ad, panel_cls);
                    if (mpnl) {
                        mono_runtime_object_init(mpnl);
                        set_prop_direct_str(panel_cls, mpnl, "Name",
                                            mono_string_new(ad, "vi_menu_bg"));
                        set_prop_direct_float(panel_cls, mpnl, "X", 660.0f);
                        set_prop_direct_float(panel_cls, mpnl, "Y", 100.0f);
                        set_prop_direct_float(panel_cls, mpnl, "Width", 600.0f);
                        set_prop_direct_float(panel_cls, mpnl, "Height", 400.0f);
                        MonoObject *mbg = make_color(ad, pui,
                            0.05f, 0.05f, 0.1f, 0.88f);
                        if (mbg) set_prop_object(panel_cls, mpnl,
                                                 "BackgroundColor", mbg);
                        set_prop_direct_int(panel_cls, mpnl, "Visible", 0);
                        set_prop_direct_int(panel_cls, mpnl, "PositionType", 1);

                        void *mpnl_args[1] = { mpnl };
                        mono_runtime_invoke(append, root, mpnl_args, 0);
                        menu_panel_handle = mono_gchandle_new(mpnl, 0);

                        MonoObject *mlbl = mono_object_new(ad, label_cls);
                        if (mlbl) {
                            mono_runtime_object_init(mlbl);
                            MonoObject *mfont = make_font(ad, pui, 22);
                            MonoObject *mcolor = make_color(ad, pui,
                                1.0f, 1.0f, 1.0f, 0.95f);
                            set_prop_direct_str(label_cls, mlbl, "Name",
                                mono_string_new(ad, "vi_menu_lbl"));
                            set_prop_direct_float(label_cls, mlbl, "X", 30.0f);
                            set_prop_direct_float(label_cls, mlbl, "Y", 20.0f);
                            set_prop_direct_float(label_cls, mlbl, "Width", 540.0f);
                            set_prop_direct_int(label_cls, mlbl,
                                "NumberOfLines", 12);
                            set_prop_direct_int(label_cls, mlbl,
                                "FitHeightToText", 1);
                            if (mfont) set_prop_object(label_cls, mlbl,
                                                       "Font", mfont);
                            if (mcolor) set_prop_object(label_cls, mlbl,
                                                        "TextColor", mcolor);
                            set_prop_direct_str(label_cls, mlbl, "Text",
                                mono_string_new(ad, ""));
                            void *mlbl_args[1] = { mlbl };
                            mono_runtime_invoke(append, mpnl, mlbl_args, 0);
                            menu_label_handle = mono_gchandle_new(mlbl, 0);
                        }
                    }
                    created = 1;
                    a->stage = 20;
                }
            }
        }

        if (created) {
            uint32_t hb = a->heartbeat;
            if (hb != last_hb) {
                last_hb = hb;
                stale_count = 0;
                if (hidden_by_timeout) hidden_by_timeout = 0;
            } else {
                stale_count++;
                if (stale_count >= 600 && !hidden_by_timeout) {
                    hidden_by_timeout = 1;
                    MonoObject *pnl = mono_gchandle_get_target(panel_handle);
                    MonoObject *menu_pnl = menu_panel_handle
                        ? mono_gchandle_get_target(menu_panel_handle) : 0;
                    if (pnl) set_prop_direct_int(panel_cls, pnl, "Visible", 0);
                    if (menu_pnl) set_prop_direct_int(panel_cls, menu_pnl, "Visible", 0);
                    prev_text[0] = 0;
                    prev_menu_vis = 0;
                    usleep(200000);
                    continue;
                }
            }
            if (hidden_by_timeout) { usleep(500000); continue; }

            MonoObject *pnl = mono_gchandle_get_target(panel_handle);
            MonoObject *lbl = mono_gchandle_get_target(label_handle);
            MonoObject *menu_pnl = menu_panel_handle
                ? mono_gchandle_get_target(menu_panel_handle) : 0;
            MonoObject *menu_lbl = menu_label_handle
                ? mono_gchandle_get_target(menu_label_handle) : 0;

            int vis = a->menu_visible;
            if (vis != prev_menu_vis) {
                if (menu_pnl)
                    set_prop_direct_int(panel_cls, menu_pnl, "Visible", vis);
                if (pnl && vis)
                    set_prop_direct_int(panel_cls, pnl, "Visible", 0);
                prev_menu_vis = vis;
            }

            if (vis && menu_lbl) {
                char mcur[512];
                ol_memcpy(mcur, (const void *)a->menu_text, 512);
                mcur[511] = 0;
                if (ol_strcmp(mcur, prev_menu)) {
                    set_prop_direct_str(label_cls, menu_lbl, "Text",
                                        mono_string_new(ad, mcur));
                    ol_memcpy(prev_menu, mcur, 512);
                }
            }

            if (!vis) {
                if (lbl && a->text[0]) {
                    char cur[64];
                    ol_memcpy(cur, (const void *)a->text, 64);
                    cur[63] = 0;
                    if (ol_strcmp(cur, prev_text)) {
                        set_prop_direct_str(label_cls, lbl, "Text",
                                            mono_string_new(ad, cur));
                        ol_memcpy(prev_text, cur, 64);
                        if (pnl)
                            set_prop_direct_int(panel_cls, pnl, "Visible", 1);
                    }
                } else if (pnl && prev_text[0]) {
                    set_prop_direct_int(panel_cls, pnl, "Visible", 0);
                    prev_text[0] = 0;
                }
            }
        }

        usleep(50000);
    }

    if (panel_handle) mono_gchandle_free(panel_handle);
    if (label_handle) mono_gchandle_free(label_handle);
    if (hdr_handle) mono_gchandle_free(hdr_handle);
    if (menu_panel_handle) mono_gchandle_free(menu_panel_handle);
    if (menu_label_handle) mono_gchandle_free(menu_label_handle);
    return 0;
}

void *_start(void *arg) {
    return overlay_main(arg);
}
