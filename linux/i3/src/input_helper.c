/*
 * input_helper.c -- Auxiliar de touchpad, rolagem pelo numpad e repeticao
 * adaptativa de teclado para i3/X11.
 *
 * Funcionalidades:
 *   1. Reduz a sensibilidade da rolagem no touchpad ajustando
 *      "libinput Scrolling Pixel Distance" (padrao 45; intervalo [10, 50]).
 *   2. Rolagem usando KP_8 (sobe / ver mensagens antigas) e KP_2 (desce)
 *      apenas quando NumLock esta desativado, via valuator XI2 (XIScrollTypeVertical)
 *      para funcionar nativamente no kitty, terminais e navegadores.
 *   3. Repeticao adaptativa de teclado (via XI_RawKeyPress/Release + XKB):
 *      - Navegacao, selecao e delecao (BackSpace, Delete, setas, Home, End,
 *        PageUp, PageDown, Shift+setas, Ctrl+BackSpace/setas): 185 ms / 45 Hz.
 *      - Digitacao de texto (letras, numeros, simbolos, espaco): 320 ms / 25 Hz.
 *      - Enter (Return / KP_Enter) e atalhos com Ctrl/Super/Alt (Ctrl+C, Ctrl+V,
 *        etc.): auto-repeat desativado para evitar comandos e colagens duplicadas.
 */

#define _POSIX_C_SOURCE 200809L

#include <X11/XKBlib.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/extensions/XInput.h>
#include <X11/extensions/XInput2.h>
#include <X11/extensions/XTest.h>
#include <X11/keysym.h>

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_SCROLL_PIXEL_DIST 45
#define MIN_SCROLL_PIXEL_DIST 10
#define MAX_SCROLL_PIXEL_DIST 50

#define KP_REPEAT_INITIAL_MS 180
#define KP_REPEAT_STEP_MS 55

/* Perfis de auto-repeat XKB (delay em ms, intervalo entre repeticoes em ms). */
#define FAST_REPEAT_DELAY_MS 185
#define FAST_REPEAT_INTERVAL_MS 22   /* ~45 Hz */
#define TYPING_REPEAT_DELAY_MS 320
#define TYPING_REPEAT_INTERVAL_MS 40 /* 25 Hz */

enum {
    KEY_KIND_TYPING = 0,
    KEY_KIND_FAST_NAV = 1,
    KEY_KIND_PREARM_MOD = 2,
    KEY_KIND_NO_REPEAT = 3,
};

enum {
    REPEAT_PROFILE_NONE = 0,
    REPEAT_PROFILE_TYPING = 1,
    REPEAT_PROFILE_FAST = 2,
};

typedef struct {
    KeyCode kc_kp8;
    KeyCode kc_kp2;
    unsigned int numlock_mask;
    int scroll_dev_id;
    int vert_scroll_axis;
    int vert_scroll_inc;
    int kp8_held;
    int kp2_held;
    int64_t kp8_next_ms;
    int64_t kp2_next_ms;
} NumpadScrollState;

typedef struct {
    unsigned char key_kind[256];
    unsigned char suppressed[256];
    int active_profile;
    unsigned int shortcut_mods_mask;
} KeyRepeatState;

static volatile sig_atomic_t g_running = 1;
static char g_pid_path[256];

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sleep_ms(int ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

static void handle_sig(int sig) {
    (void)sig;
    g_running = 0;
}

static int x11_err(Display *dpy, XErrorEvent *ev) {
    (void)dpy;
    (void)ev;
    return 0;
}

static void init_pid_path(void) {
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt || rt[0] == '\0' || access(rt, W_OK | X_OK) != 0) {
        rt = "/tmp";
    }
    snprintf(g_pid_path, sizeof(g_pid_path), "%s/i3-input-helper-%lu.pid",
             rt, (unsigned long)getuid());
}

static void replace_previous_daemon(void) {
    FILE *f = fopen(g_pid_path, "r");
    if (!f) return;
    long old_pid = 0;
    if (fscanf(f, "%ld", &old_pid) == 1 && old_pid > 1 && old_pid != (long)getpid()) {
        char proc_comm[64];
        snprintf(proc_comm, sizeof(proc_comm), "/proc/%ld/comm", old_pid);
        FILE *cf = fopen(proc_comm, "r");
        int is_ours = 0;
        if (cf) {
            char name[64] = {0};
            if (fgets(name, sizeof(name), cf)) {
                is_ours = (strncmp(name, "input-helper", 12) == 0);
            }
            fclose(cf);
        }
        if (is_ours && kill((pid_t)old_pid, SIGTERM) == 0) {
            for (int i = 0; i < 25; i++) {
                if (kill((pid_t)old_pid, 0) != 0) break;
                sleep_ms(20);
            }
        }
    }
    fclose(f);
}

static int str_contains_ci(const char *haystack, const char *needle) {
    if (!haystack || !needle) return 0;
    size_t nlen = strlen(needle);
    if (nlen == 0) return 1;
    for (const char *p = haystack; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) return 1;
    }
    return 0;
}

static int device_has_prop(Display *dpy, int deviceid, Atom prop) {
    if (prop == None) return 0;
    int nprops = 0;
    Atom *props = XIListProperties(dpy, deviceid, &nprops);
    if (!props) return 0;
    int found = 0;
    for (int i = 0; i < nprops; i++) {
        if (props[i] == prop) {
            found = 1;
            break;
        }
    }
    XFree(props);
    return found;
}

/* Ajusta a sensibilidade da rolagem do touchpad e localiza o valuator vertical XI2. */
static void apply_touchpad_x11_config(Display *dpy, int scroll_pixel_dist, NumpadScrollState *ns) {
    Atom prop_scroll = XInternAtom(dpy, "libinput Scrolling Pixel Distance", True);
    int ndevs = 0;
    XIDeviceInfo *devs = XIQueryDevice(dpy, XIAllDevices, &ndevs);
    if (!devs) return;

    int best_dev = -1;
    int best_axis = -1;
    int best_inc = 120;

    for (int i = 0; i < ndevs; i++) {
        XIDeviceInfo *d = &devs[i];
        if (d->use != XISlavePointer || !d->enabled) continue;

        int is_tp = str_contains_ci(d->name, "Touchpad") ||
                    device_has_prop(dpy, d->deviceid, prop_scroll);

        for (int c = 0; c < d->num_classes; c++) {
            if (d->classes[c]->type == XIScrollClass) {
                XIScrollClassInfo *sc = (XIScrollClassInfo *)d->classes[c];
                if (sc->scroll_type == XIScrollTypeVertical) {
                    if (best_dev < 0 || is_tp) {
                        best_dev = d->deviceid;
                        best_axis = sc->number;
                        best_inc = (sc->increment > 1.0) ? (int)(sc->increment + 0.5) : 120;
                    }
                }
            }
        }

        if (!is_tp) continue;

        if (device_has_prop(dpy, d->deviceid, prop_scroll)) {
            unsigned long val = (unsigned long)scroll_pixel_dist;
            XIChangeProperty(dpy, d->deviceid, prop_scroll, XA_CARDINAL, 32,
                             XIPropModeReplace, (unsigned char *)&val, 1);
        }

        XDevice *xdev = XOpenDevice(dpy, (XID)d->deviceid);
        if (xdev) {
            unsigned char map[32] = {0};
            int nmap = XGetDeviceButtonMapping(dpy, xdev, map, (int)sizeof(map));
            if (nmap >= 2 && map[1] == 0) {
                map[1] = 2; /* Mantem o mapeamento padrao do Button 2 no touchpad. */
                XSetDeviceButtonMapping(dpy, xdev, map, nmap);
            }
            XCloseDevice(dpy, xdev);
        }
    }

    if (ns) {
        ns->scroll_dev_id = best_dev;
        ns->vert_scroll_axis = best_axis;
        ns->vert_scroll_inc = best_inc;
    }

    XIFreeDeviceInfo(devs);
    XFlush(dpy);
}

static void set_key_autorepeat(Display *dpy, unsigned int kc, int on) {
    if (kc < 8 || kc > 255) return;
    XKeyboardControl ctrl;
    ctrl.key = (int)kc;
    ctrl.auto_repeat_mode = on ? AutoRepeatModeOn : AutoRepeatModeOff;
    XChangeKeyboardControl(dpy, KBKey | KBAutoRepeatMode, &ctrl);
}

static void apply_repeat_profile(Display *dpy, KeyRepeatState *kr, int profile) {
    if (kr->active_profile == profile) return;
    kr->active_profile = profile;
    if (profile == REPEAT_PROFILE_FAST) {
        XkbSetAutoRepeatRate(dpy, XkbUseCoreKbd, FAST_REPEAT_DELAY_MS, FAST_REPEAT_INTERVAL_MS);
    } else {
        XkbSetAutoRepeatRate(dpy, XkbUseCoreKbd, TYPING_REPEAT_DELAY_MS, TYPING_REPEAT_INTERVAL_MS);
    }
}

static int classify_keysym(KeySym sym) {
    switch (sym) {
    /* Navegacao, selecao e delecao: mantem repeticao rapida (185 ms / 45 Hz). */
    case XK_BackSpace:
    case XK_Delete:
    case XK_KP_Delete:
    case XK_Left:
    case XK_Right:
    case XK_Up:
    case XK_Down:
    case XK_Home:
    case XK_End:
    case XK_Prior:
    case XK_Next:
    case XK_KP_Left:
    case XK_KP_Right:
    case XK_KP_Home:
    case XK_KP_End:
    case XK_KP_Prior:
    case XK_KP_Next:
        return KEY_KIND_FAST_NAV;

    /* Modificadores que antecedem selecao (Shift+setas) ou delecao (Ctrl+BackSpace). */
    case XK_Shift_L:
    case XK_Shift_R:
    case XK_Control_L:
    case XK_Control_R:
        return KEY_KIND_PREARM_MOD;

    /* Teclas de comando/modificadores que nunca devem repetir sozinhas. */
    case XK_Return:
    case XK_KP_Enter:
    case XK_Escape:
    case XK_Caps_Lock:
    case XK_Num_Lock:
    case XK_Scroll_Lock:
    case XK_Super_L:
    case XK_Super_R:
    case XK_Hyper_L:
    case XK_Hyper_R:
    case XK_Alt_L:
    case XK_Alt_R:
    case XK_Meta_L:
    case XK_Meta_R:
    case XK_ISO_Level3_Shift:
        return KEY_KIND_NO_REPEAT;

    default:
        return KEY_KIND_TYPING;
    }
}

static void rebuild_key_repeat_table(Display *dpy, KeyRepeatState *kr) {
    memset(kr->key_kind, KEY_KIND_TYPING, sizeof(kr->key_kind));
    memset(kr->suppressed, 0, sizeof(kr->suppressed));
    kr->shortcut_mods_mask = ControlMask | Mod1Mask | Mod4Mask | Mod3Mask;

    int min_kc = 8, max_kc = 255;
    XDisplayKeycodes(dpy, &min_kc, &max_kc);
    if (min_kc < 8) min_kc = 8;
    if (max_kc > 255) max_kc = 255;

    for (int kc = min_kc; kc <= max_kc; kc++) {
        KeySym sym = XkbKeycodeToKeysym(dpy, (KeyCode)kc, 0, 0);
        int kind = classify_keysym(sym);
        kr->key_kind[kc] = (unsigned char)kind;
        if (kind == KEY_KIND_NO_REPEAT || kind == KEY_KIND_PREARM_MOD) {
            set_key_autorepeat(dpy, (unsigned int)kc, 0);
        } else {
            set_key_autorepeat(dpy, (unsigned int)kc, 1);
        }
    }

    kr->active_profile = REPEAT_PROFILE_NONE;
    apply_repeat_profile(dpy, kr, REPEAT_PROFILE_TYPING);
    XFlush(dpy);
}

static int has_shortcut_modifier_active(Display *dpy, unsigned int mask) {
    XkbStateRec st;
    if (XkbGetState(dpy, XkbUseCoreKbd, &st) == Success) {
        return (st.mods & mask) != 0;
    }
    return 0;
}

static void handle_raw_key_press(Display *dpy, KeyRepeatState *kr, const XIRawEvent *raw) {
    if (raw->flags & XIKeyRepeat) return;
    int kc = raw->detail;
    if (kc < 8 || kc > 255) return;

    unsigned char kind = kr->key_kind[kc];
    if (kind == KEY_KIND_FAST_NAV) {
        apply_repeat_profile(dpy, kr, REPEAT_PROFILE_FAST);
        XFlush(dpy);
        return;
    }

    if (kind == KEY_KIND_PREARM_MOD) {
        /* Pre-arma o perfil rapido para que Shift+setas ou Ctrl+BackSpace/setas
         * ja iniciem com delay de 185 ms logo no primeiro toque. */
        apply_repeat_profile(dpy, kr, REPEAT_PROFILE_FAST);
        XFlush(dpy);
        return;
    }

    if (kind == KEY_KIND_NO_REPEAT) {
        return;
    }

    /* Tecla de digitacao (letra, numero, simbolo, espaco):
     * 1) Se Ctrl/Super/Alt/Hyper estiver ativo (ex.: Ctrl+C, Ctrl+V), cancela
     *    imediatamente o auto-repeat dessa tecla no Xorg (AccessXCancelRepeatKey).
     * 2) Se o perfil estava em FAST (ex.: primeira letra logo apos BackSpace ou
     *    Shift+letra), cancela o timer de 185 ms ja agendado no Xorg para esta tecla
     *    e volta para o perfil TYPING (320 ms / 25 Hz). */
    if (kr->active_profile == REPEAT_PROFILE_FAST ||
        has_shortcut_modifier_active(dpy, kr->shortcut_mods_mask)) {
        set_key_autorepeat(dpy, (unsigned int)kc, 0);
        kr->suppressed[kc] = 1;
    }
    apply_repeat_profile(dpy, kr, REPEAT_PROFILE_TYPING);
    XFlush(dpy);
}

static void handle_raw_key_release(Display *dpy, KeyRepeatState *kr, const XIRawEvent *raw) {
    int kc = raw->detail;
    if (kc < 8 || kc > 255) return;

    if (kr->suppressed[kc]) {
        kr->suppressed[kc] = 0;
        if (kr->key_kind[kc] == KEY_KIND_TYPING) {
            set_key_autorepeat(dpy, (unsigned int)kc, 1);
            XFlush(dpy);
        }
    }
}

static unsigned int detect_numlock_mask(Display *dpy) {
    unsigned int mask = Mod2Mask;
    KeyCode kc_nmlk = XKeysymToKeycode(dpy, XK_Num_Lock);
    XModifierKeymap *mm = XGetModifierMapping(dpy);
    if (mm) {
        for (int mod = 0; mod < 8; mod++) {
            for (int k = 0; k < mm->max_keypermod; k++) {
                KeyCode kc = mm->modifiermap[mod * mm->max_keypermod + k];
                if (kc != 0 && kc == kc_nmlk) {
                    mask = (1u << mod);
                    XFreeModifiermap(mm);
                    return mask;
                }
            }
        }
        XFreeModifiermap(mm);
    }
    return mask;
}

static void ungrab_numpad_scroll(Display *dpy, NumpadScrollState *ns) {
    Window root = DefaultRootWindow(dpy);
    if (ns->kc_kp8) XUngrabKey(dpy, ns->kc_kp8, AnyModifier, root);
    if (ns->kc_kp2) XUngrabKey(dpy, ns->kc_kp2, AnyModifier, root);
}

static void grab_numpad_scroll(Display *dpy, NumpadScrollState *ns) {
    Window root = DefaultRootWindow(dpy);
    ungrab_numpad_scroll(dpy, ns);

    ns->numlock_mask = detect_numlock_mask(dpy);
    KeyCode kc_kp8 = XKeysymToKeycode(dpy, XK_KP_Up);
    KeyCode kc_kp2 = XKeysymToKeycode(dpy, XK_KP_Down);
    KeyCode kc_up = XKeysymToKeycode(dpy, XK_Up);
    KeyCode kc_down = XKeysymToKeycode(dpy, XK_Down);

    /* Garante que apenas o numpad seja capturado, nunca as setas dedicadas. */
    ns->kc_kp8 = (kc_kp8 != 0 && kc_kp8 != kc_up) ? kc_kp8 : 0;
    ns->kc_kp2 = (kc_kp2 != 0 && kc_kp2 != kc_down) ? kc_kp2 : 0;

    unsigned int masks[2] = {0, LockMask};
    int count = (ns->numlock_mask == LockMask) ? 1 : 2;
    for (int i = 0; i < count; i++) {
        if (ns->kc_kp8) {
            XGrabKey(dpy, ns->kc_kp8, masks[i], root, False, GrabModeAsync, GrabModeAsync);
        }
        if (ns->kc_kp2) {
            XGrabKey(dpy, ns->kc_kp2, masks[i], root, False, GrabModeAsync, GrabModeAsync);
        }
    }
    XSync(dpy, False);
}

static int is_key_down(Display *dpy, KeyCode kc) {
    if (kc == 0) return 0;
    char keys[32];
    XQueryKeymap(dpy, keys);
    return (keys[kc / 8] >> (kc % 8)) & 1;
}

static int is_numlock_on(Display *dpy, unsigned int numlock_mask) {
    XkbStateRec st;
    memset(&st, 0, sizeof(st));
    if (XkbGetState(dpy, XkbUseCoreKbd, &st) == Success) {
        return (st.mods & numlock_mask) != 0;
    }
    return 0;
}

/* Se o cursor do mouse estiver fora da janela ativa, move-o para dentro dela
 * para que o evento de rolagem chegue ao terminal/aplicativo em foco. */
static void ensure_pointer_in_active_window(Display *dpy) {
    Atom net_active = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", True);
    if (net_active == None) return;

    Window root = DefaultRootWindow(dpy);
    Atom type = None;
    int fmt = 0;
    unsigned long nitems = 0, after = 0;
    unsigned char *prop = NULL;
    if (XGetWindowProperty(dpy, root, net_active, 0, 1, False, XA_WINDOW,
                           &type, &fmt, &nitems, &after, &prop) != Success ||
        !prop) {
        return;
    }
    Window awin = (nitems == 1 && fmt == 32) ? *(Window *)prop : None;
    XFree(prop);
    if (awin == None || awin == root) return;

    XWindowAttributes attr;
    if (!XGetWindowAttributes(dpy, awin, &attr) || attr.map_state != IsViewable ||
        attr.width <= 4 || attr.height <= 4) {
        return;
    }

    int ax = 0, ay = 0;
    Window child = None;
    if (!XTranslateCoordinates(dpy, awin, root, 0, 0, &ax, &ay, &child)) return;

    Window r_ret = None, c_ret = None;
    int rx = 0, ry = 0, wx = 0, wy = 0;
    unsigned int mask = 0;
    if (!XQueryPointer(dpy, root, &r_ret, &c_ret, &rx, &ry, &wx, &wy, &mask)) return;

    if (rx < ax || rx >= ax + attr.width || ry < ay || ry >= ay + attr.height) {
        XWarpPointer(dpy, None, awin, 0, 0, 0, 0, attr.width / 2, attr.height / 2);
        XSync(dpy, False);
    }
}

/*
 * Emite rolagem via valuator XI2 (XIScrollTypeVertical).
 * dir < 0: rolar para cima (ver mensagens antigas / Button 4).
 * dir > 0: rolar para baixo (Button 5).
 * prime != 0: envia um micro-passo previo de 1 unidade para inicializar o
 *             has_prev_value do GLFW/kitty apos FocusOut(NotifyGrab).
 */
static void emit_scroll_step(Display *dpy, const NumpadScrollState *ns, int dir, int prime) {
    ensure_pointer_in_active_window(dpy);

    if (ns->scroll_dev_id >= 0 && ns->vert_scroll_axis >= 0) {
        XDevice *xdev = XOpenDevice(dpy, (XID)ns->scroll_dev_id);
        if (xdev) {
            int inc = ns->vert_scroll_inc > 0 ? ns->vert_scroll_inc : 120;
            if (prime) {
                int pdelta = (dir < 0) ? -1 : 1;
                XTestFakeDeviceMotionEvent(dpy, xdev, True, ns->vert_scroll_axis,
                                           &pdelta, 1, CurrentTime);
                XSync(dpy, False);
            }
            int delta = (dir < 0) ? -inc : inc;
            XTestFakeDeviceMotionEvent(dpy, xdev, True, ns->vert_scroll_axis,
                                       &delta, 1, CurrentTime);
            XCloseDevice(dpy, xdev);
            XFlush(dpy);
            return;
        }
    }

    unsigned int button = (dir < 0) ? 4 : 5;
    XTestFakeButtonEvent(dpy, button, True, CurrentTime);
    XTestFakeButtonEvent(dpy, button, False, CurrentTime);
    XFlush(dpy);
}

static void handle_numpad_key_event(Display *dpy, NumpadScrollState *ns, const XKeyEvent *kev) {
    if (kev->keycode != ns->kc_kp8 && kev->keycode != ns->kc_kp2) return;

    int64_t now = now_ms();
    if (kev->type == KeyPress) {
        if (kev->state & ns->numlock_mask) return;
        if (kev->keycode == ns->kc_kp8) {
            if (!ns->kp8_held) {
                ns->kp8_held = 1;
                ns->kp8_next_ms = now + KP_REPEAT_INITIAL_MS;
                /* 8 (cima): rola para cima (ver mensagens antigas). */
                emit_scroll_step(dpy, ns, -1, 1);
            }
        } else if (kev->keycode == ns->kc_kp2) {
            if (!ns->kp2_held) {
                ns->kp2_held = 1;
                ns->kp2_next_ms = now + KP_REPEAT_INITIAL_MS;
                /* 2 (baixo): rola para baixo (mensagens mais recentes). */
                emit_scroll_step(dpy, ns, +1, 1);
            }
        }
    } else if (kev->type == KeyRelease) {
        if (kev->keycode == ns->kc_kp8 && !is_key_down(dpy, ns->kc_kp8)) {
            ns->kp8_held = 0;
        } else if (kev->keycode == ns->kc_kp2 && !is_key_down(dpy, ns->kc_kp2)) {
            ns->kp2_held = 0;
        }
    }
}

static void tick_numpad_scroll(Display *dpy, NumpadScrollState *ns, int64_t now) {
    if (!ns->kp8_held && !ns->kp2_held) return;

    int numlock_on = is_numlock_on(dpy, ns->numlock_mask);
    if (ns->kp8_held) {
        if (numlock_on || !is_key_down(dpy, ns->kc_kp8)) {
            ns->kp8_held = 0;
        } else if (now >= ns->kp8_next_ms) {
            emit_scroll_step(dpy, ns, -1, 0);
            ns->kp8_next_ms = now + KP_REPEAT_STEP_MS;
        }
    }
    if (ns->kp2_held) {
        if (numlock_on || !is_key_down(dpy, ns->kc_kp2)) {
            ns->kp2_held = 0;
        } else if (now >= ns->kp2_next_ms) {
            emit_scroll_step(dpy, ns, +1, 0);
            ns->kp2_next_ms = now + KP_REPEAT_STEP_MS;
        }
    }
}

static int compute_poll_timeout_ms(const NumpadScrollState *ns, int64_t now) {
    int timeout = -1;

    if (ns->kp8_held) {
        int rem = (int)(ns->kp8_next_ms - now);
        if (rem < 1) rem = 1;
        if (timeout < 0 || rem < timeout) timeout = rem;
    }
    if (ns->kp2_held) {
        int rem = (int)(ns->kp2_next_ms - now);
        if (rem < 1) rem = 1;
        if (timeout < 0 || rem < timeout) timeout = rem;
    }

    return timeout;
}

static int run_daemon(int replace, int scroll_dist) {
    if (replace) replace_previous_daemon();

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sig;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) {
        fprintf(stderr, "input-helper: nao foi possivel abrir DISPLAY\n");
        return 1;
    }
    XSetErrorHandler(x11_err);

    int xi_opcode = 0, xi_ev = 0, xi_err = 0;
    int has_xi = XQueryExtension(dpy, "XInputExtension", &xi_opcode, &xi_ev, &xi_err);
    if (has_xi) {
        int maj = 2, min = 2;
        XIQueryVersion(dpy, &maj, &min);

        unsigned char hier_mask[XIMaskLen(XI_HierarchyChanged)] = {0};
        XISetMask(hier_mask, XI_HierarchyChanged);

        unsigned char raw_mask[XIMaskLen(XI_RawKeyRelease)] = {0};
        XISetMask(raw_mask, XI_RawKeyPress);
        XISetMask(raw_mask, XI_RawKeyRelease);

        XIEventMask evmasks[2] = {
            {.deviceid = XIAllDevices, .mask_len = (int)sizeof(hier_mask), .mask = hier_mask},
            {.deviceid = XIAllMasterDevices, .mask_len = (int)sizeof(raw_mask), .mask = raw_mask},
        };
        XISelectEvents(dpy, DefaultRootWindow(dpy), evmasks, 2);
    }

    int xt_ev = 0, xt_err = 0, xt_maj = 0, xt_min = 0;
    if (!XTestQueryExtension(dpy, &xt_ev, &xt_err, &xt_maj, &xt_min)) {
        fprintf(stderr, "input-helper: extensao XTest indisponivel\n");
        XCloseDisplay(dpy);
        return 1;
    }

    int xkb_opcode = 0, xkb_ev = 0, xkb_err = 0;
    int xkb_maj = XkbMajorVersion, xkb_min = XkbMinorVersion;
    if (XkbQueryExtension(dpy, &xkb_opcode, &xkb_ev, &xkb_err, &xkb_maj, &xkb_min)) {
        Bool detectable = False;
        XkbSetDetectableAutoRepeat(dpy, True, &detectable);
        XkbSelectEvents(dpy, XkbUseCoreKbd, XkbNewKeyboardNotifyMask, XkbNewKeyboardNotifyMask);
    }

    FILE *pf = fopen(g_pid_path, "w");
    if (pf) {
        fprintf(pf, "%ld\n", (long)getpid());
        fclose(pf);
    }

    NumpadScrollState ns;
    memset(&ns, 0, sizeof(ns));
    ns.scroll_dev_id = -1;
    ns.vert_scroll_axis = -1;
    ns.vert_scroll_inc = 120;

    KeyRepeatState kr;
    memset(&kr, 0, sizeof(kr));

    apply_touchpad_x11_config(dpy, scroll_dist, &ns);
    grab_numpad_scroll(dpy, &ns);
    rebuild_key_repeat_table(dpy, &kr);

    int x11_fd = ConnectionNumber(dpy);
    while (g_running) {
        while (XPending(dpy) > 0) {
            XEvent ev;
            XNextEvent(dpy, &ev);

            if (ev.type == KeyPress || ev.type == KeyRelease) {
                handle_numpad_key_event(dpy, &ns, &ev.xkey);
            } else if (ev.type == MappingNotify) {
                XRefreshKeyboardMapping(&ev.xmapping);
                if (ev.xmapping.request == MappingKeyboard ||
                    ev.xmapping.request == MappingModifier) {
                    grab_numpad_scroll(dpy, &ns);
                    rebuild_key_repeat_table(dpy, &kr);
                }
            } else if (xkb_ev && ev.type == xkb_ev) {
                XkbEvent *xev = (XkbEvent *)&ev;
                if (xev->any.xkb_type == XkbNewKeyboardNotify &&
                    (xev->new_kbd.changed & XkbNKN_KeycodesMask)) {
                    grab_numpad_scroll(dpy, &ns);
                    rebuild_key_repeat_table(dpy, &kr);
                }
            } else if (has_xi && ev.type == GenericEvent && ev.xcookie.extension == xi_opcode) {
                if (XGetEventData(dpy, &ev.xcookie)) {
                    if (ev.xcookie.evtype == XI_HierarchyChanged) {
                        apply_touchpad_x11_config(dpy, scroll_dist, &ns);
                    } else if (ev.xcookie.evtype == XI_RawKeyPress) {
                        handle_raw_key_press(dpy, &kr, (const XIRawEvent *)ev.xcookie.data);
                    } else if (ev.xcookie.evtype == XI_RawKeyRelease) {
                        handle_raw_key_release(dpy, &kr, (const XIRawEvent *)ev.xcookie.data);
                    }
                    XFreeEventData(dpy, &ev.xcookie);
                }
            }
        }

        tick_numpad_scroll(dpy, &ns, now_ms());

        struct pollfd fds[1];
        fds[0].fd = x11_fd;
        fds[0].events = POLLIN;

        int timeout = compute_poll_timeout_ms(&ns, now_ms());
        int rc = poll(fds, 1, timeout);
        if (rc < 0 && errno != EINTR) break;
    }

    ungrab_numpad_scroll(dpy, &ns);
    unlink(g_pid_path);
    XCloseDisplay(dpy);
    return 0;
}

static int parse_int_arg(const char *s, int min_v, int max_v, int *out) {
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (!s[0] || !end || *end != '\0' || v < min_v || v > max_v) return -1;
    *out = (int)v;
    return 0;
}

int main(int argc, char **argv) {
    init_pid_path();

    if (argc < 2 || strcmp(argv[1], "daemon") != 0) {
        fprintf(stderr, "Uso: %s daemon [--replace] [--scroll-distance %d..%d]\n",
                argv[0], MIN_SCROLL_PIXEL_DIST, MAX_SCROLL_PIXEL_DIST);
        return 2;
    }

    int replace = 0;
    int scroll_dist = DEFAULT_SCROLL_PIXEL_DIST;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--replace") == 0) {
            replace = 1;
        } else if (strcmp(argv[i], "--scroll-distance") == 0 && i + 1 < argc) {
            if (parse_int_arg(argv[++i], MIN_SCROLL_PIXEL_DIST, MAX_SCROLL_PIXEL_DIST,
                              &scroll_dist) != 0) {
                fprintf(stderr, "input-helper: scroll-distance invalido (use %d..%d)\n",
                        MIN_SCROLL_PIXEL_DIST, MAX_SCROLL_PIXEL_DIST);
                return 2;
            }
        } else {
            fprintf(stderr, "input-helper: argumento desconhecido: %s\n", argv[i]);
            return 2;
        }
    }

    return run_daemon(replace, scroll_dist);
}
