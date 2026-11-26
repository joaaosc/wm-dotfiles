/*
 * caps_guard.c -- Gerenciador de Caps Lock para i3/X11.
 *
 * Comportamento:
 *   - Inicia sempre com Caps Lock desligado e travado (LED apagado; a tecla
 *     vira Hyper_L/Mod3, um modificador que nunca liga maiusculas).
 *   - Toque curto em F7 (< 2 s): trava e desliga o Caps Lock e seu LED.
 *   - Segurar F7 (>= 2 s): destrava o Caps Lock/LED e abre confirmacao [y/n] no i3bar.
 *   - Comandos via socket Unix: "on", "lock", "f7-in-mode".
 */

#define _POSIX_C_SOURCE 200809L

#include <X11/XKBlib.h>
#include <X11/Xlib.h>
#include <X11/keysym.h>

#include <ctype.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define HOLD_THRESHOLD_MS 2000
#define POLL_STEP_MS 20
#define XKB_SELF_COOLDOWN_MS 800
#define MAX_XKB_BUF 4096

#define MODE_CAPS_CMD "mode \"Caps Lock: [y] ativar  [n] desativar  [Esc] cancelar\""
#define MODE_DEFAULT_CMD "mode \"default\""

static volatile sig_atomic_t g_running = 1;

static char g_sock_path[256];
static char g_state_path[256];
static char g_pid_path[256];
static char g_barpid_path[256];

static char g_locked_xkb[MAX_XKB_BUF];
static char g_unlocked_xkb[MAX_XKB_BUF];

static int g_locked = 1;
static int g_caps_on = 0;
static int g_prompt = 0;
static int g_holding_f7 = 0;
static int64_t g_last_xkb_apply_ms = 0;

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void handle_sigterm(int sig) {
    (void)sig;
    g_running = 0;
}

static int x11_error_handler(Display *dpy, XErrorEvent *ev) {
    char msg[128];
    XGetErrorText(dpy, ev->error_code, msg, sizeof(msg));
    fprintf(stderr, "caps-guard: X11 error (%d): %s\n", ev->error_code, msg);
    return 0;
}

static void init_paths(void) {
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt || rt[0] == '\0' || access(rt, W_OK | X_OK) != 0) {
        rt = "/tmp";
    }
    unsigned long uid = (unsigned long)getuid();
    snprintf(g_sock_path, sizeof(g_sock_path), "%s/i3-caps-guard-%lu.sock", rt, uid);
    snprintf(g_state_path, sizeof(g_state_path), "%s/i3-caps-guard-%lu.state", rt, uid);
    snprintf(g_pid_path, sizeof(g_pid_path), "%s/i3-caps-guard-%lu.pid", rt, uid);
    snprintf(g_barpid_path, sizeof(g_barpid_path), "%s/i3-caps-guard-%lu.barpid", rt, uid);
}

static int write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static int run_argv(char *const argv[], const char *stdin_data, char *out_buf, size_t out_cap) {
    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};

    if (stdin_data && pipe(in_pipe) != 0) return -1;
    if (out_buf && pipe(out_pipe) != 0) {
        if (stdin_data) { close(in_pipe[0]); close(in_pipe[1]); }
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        if (stdin_data) { close(in_pipe[0]); close(in_pipe[1]); }
        if (out_buf) { close(out_pipe[0]); close(out_pipe[1]); }
        return -1;
    }

    if (pid == 0) {
        if (stdin_data) {
            dup2(in_pipe[0], STDIN_FILENO);
            close(in_pipe[0]);
            close(in_pipe[1]);
        }
        if (out_buf) {
            dup2(out_pipe[1], STDOUT_FILENO);
            close(out_pipe[0]);
            close(out_pipe[1]);
        }
        execvp(argv[0], argv);
        _exit(127);
    }

    if (stdin_data) {
        close(in_pipe[0]);
        write_all(in_pipe[1], stdin_data, strlen(stdin_data));
        close(in_pipe[1]);
    }

    if (out_buf) {
        close(out_pipe[1]);
        size_t total = 0;
        while (total + 1 < out_cap) {
            ssize_t n = read(out_pipe[0], out_buf + total, out_cap - 1 - total);
            if (n < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (n == 0) break;
            total += (size_t)n;
        }
        out_buf[total] = '\0';
        close(out_pipe[0]);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void notify_status_bar(void) {
    FILE *f = fopen(g_barpid_path, "r");
    if (!f) return;
    long pid = 0;
    if (fscanf(f, "%ld", &pid) == 1 && pid > 1) {
        kill((pid_t)pid, SIGUSR1);
    }
    fclose(f);
}

static void write_state_and_notify(void) {
    char tmp_path[280];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", g_state_path);
    FILE *f = fopen(tmp_path, "w");
    if (f) {
        fprintf(f, "locked=%d\ncaps=%d\nprompt=%d\n", g_locked, g_caps_on, g_prompt);
        fclose(f);
        rename(tmp_path, g_state_path);
    }
    notify_status_bar();
}

static int is_safe_token(const char *s) {
    if (!s || s[0] == '\0') return 0;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!isalnum(c) && c != '_' && c != ',' && c != ':' && c != '+' && c != '-') {
            return 0;
        }
    }
    return 1;
}

static void trim_ws(char *s) {
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
    char *start = s;
    while (*start && isspace((unsigned char)*start)) {
        start++;
    }
    if (start != s) memmove(s, start, strlen(start) + 1);
}

static void filter_caps_options(const char *raw, char *out, size_t cap) {
    out[0] = '\0';
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", raw);
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        trim_ws(tok);
        if (tok[0] == '\0') continue;
        if (strncmp(tok, "caps:", 5) == 0 || strncmp(tok, "hyper:", 6) == 0) continue;
        if (!is_safe_token(tok)) continue;
        if (out[0] != '\0') strncat(out, ",", cap - strlen(out) - 1);
        strncat(out, tok, cap - strlen(out) - 1);
    }
}

static int inject_section(const char *src, const char *section, const char *extra,
                          char *dst, size_t cap) {
    const char *sec = strstr(src, section);
    if (!sec) return -1;
    const char *end = strstr(sec, "};");
    if (!end) return -1;

    size_t prefix_len = (size_t)(end - src);
    size_t extra_len = strlen(extra);
    size_t suffix_len = strlen(end);
    if (prefix_len + extra_len + suffix_len + 1 > cap) return -1;

    memcpy(dst, src, prefix_len);
    memcpy(dst + prefix_len, extra, extra_len);
    memcpy(dst + prefix_len + extra_len, end, suffix_len + 1);
    return 0;
}

static void build_keymaps(void) {
    char q_out[1024] = {0};
    char *q_argv[] = {"setxkbmap", "-query", NULL};
    char model[64] = "abnt2";
    char layout[64] = "br";
    char variant[64] = "";
    char options[256] = "altwin:swap_lalt_lwin";

    if (run_argv(q_argv, NULL, q_out, sizeof(q_out)) == 0) {
        char *save = NULL;
        for (char *line = strtok_r(q_out, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            char *colon = strchr(line, ':');
            if (!colon) continue;
            *colon = '\0';
            char *val = colon + 1;
            trim_ws(line);
            trim_ws(val);
            if (strcmp(line, "model") == 0 && is_safe_token(val)) {
                snprintf(model, sizeof(model), "%s", val);
            } else if (strcmp(line, "layout") == 0 && is_safe_token(val)) {
                snprintf(layout, sizeof(layout), "%s", val);
            } else if (strcmp(line, "variant") == 0 && is_safe_token(val)) {
                snprintf(variant, sizeof(variant), "%s", val);
            } else if (strcmp(line, "options") == 0) {
                filter_caps_options(val, options, sizeof(options));
            }
        }
    }

    char *p_argv[12];
    int idx = 0;
    p_argv[idx++] = "setxkbmap";
    p_argv[idx++] = "-model";
    p_argv[idx++] = model;
    p_argv[idx++] = "-layout";
    p_argv[idx++] = layout;
    if (variant[0] != '\0') {
        p_argv[idx++] = "-variant";
        p_argv[idx++] = variant;
    }
    p_argv[idx++] = "-option";
    p_argv[idx++] = "";
    if (options[0] != '\0') {
        p_argv[idx++] = "-option";
        p_argv[idx++] = options;
    }
    p_argv[idx++] = "-print";
    p_argv[idx] = NULL;

    char base_xkb[MAX_XKB_BUF] = {0};
    if (run_argv(p_argv, NULL, base_xkb, sizeof(base_xkb)) != 0 ||
        strstr(base_xkb, "xkb_keymap") == NULL) {
        snprintf(base_xkb, sizeof(base_xkb),
                 "xkb_keymap {\n"
                 "    xkb_keycodes  { include \"evdev+aliases(qwerty)\" };\n"
                 "    xkb_types     { include \"complete\" };\n"
                 "    xkb_compat    { include \"complete\" };\n"
                 "    xkb_symbols   { include \"pc+br+inet(evdev)+altwin(swap_lalt_lwin)\" };\n"
                 "    xkb_geometry  { include \"pc(abnt2)\" };\n"
                 "};\n");
    }

    const char *locked_compat =
        "\n        indicator \"Caps Lock\" {\n"
        "            !allowExplicit;\n"
        "            modifiers = None;\n"
        "        };\n    ";
    /* Travado: a tecla nao liga o Caps Lock, mas segurada e o modificador
     * Hyper (Mod3), livre no i3 e usado nos atalhos do kitty (hyper+...). */
    const char *locked_syms =
        "\n        replace key <CAPS> {\n"
        "            type[Group1] = \"ONE_LEVEL\",\n"
        "            symbols[Group1] = [ Hyper_L ]\n"
        "        };\n"
        "        modifier_map Mod3 { <CAPS> };\n    ";

    const char *unlocked_compat =
        "\n        indicator \"Caps Lock\" {\n"
        "            !allowExplicit;\n"
        "            whichModState = Locked;\n"
        "            modifiers = Lock;\n"
        "        };\n    ";
    const char *unlocked_syms =
        "\n        replace key <CAPS> {\n"
        "            type[Group1] = \"ONE_LEVEL\",\n"
        "            symbols[Group1] = [ Caps_Lock ]\n"
        "        };\n"
        "        modifier_map Lock { Caps_Lock };\n    ";

    char tmp[MAX_XKB_BUF];
    if (inject_section(base_xkb, "xkb_compat", locked_compat, tmp, sizeof(tmp)) != 0 ||
        inject_section(tmp, "xkb_symbols", locked_syms, g_locked_xkb, sizeof(g_locked_xkb)) != 0) {
        fprintf(stderr, "caps-guard: falha ao montar keymap travado\n");
        snprintf(g_locked_xkb, sizeof(g_locked_xkb), "%s", base_xkb);
    }

    if (inject_section(base_xkb, "xkb_compat", unlocked_compat, tmp, sizeof(tmp)) != 0 ||
        inject_section(tmp, "xkb_symbols", unlocked_syms, g_unlocked_xkb, sizeof(g_unlocked_xkb)) != 0) {
        fprintf(stderr, "caps-guard: falha ao montar keymap destravado\n");
        snprintf(g_unlocked_xkb, sizeof(g_unlocked_xkb), "%s", base_xkb);
    }
}

static KeyCode grab_f7(Display *dpy) {
    Window root = DefaultRootWindow(dpy);
    KeyCode kc = XKeysymToKeycode(dpy, XK_F7);
    if (kc == 0) return 0;

    unsigned int masks[4] = {0, LockMask, Mod2Mask, LockMask | Mod2Mask};
    XUngrabKey(dpy, kc, AnyModifier, root);
    for (int i = 0; i < 4; i++) {
        XGrabKey(dpy, kc, masks[i], root, False, GrabModeAsync, GrabModeAsync);
    }
    XSync(dpy, False);
    return kc;
}

static void apply_xkb(Display *dpy, const char *xkb_text) {
    const char *disp = DisplayString(dpy);
    if (!disp || disp[0] == '\0') disp = getenv("DISPLAY");
    if (!disp) disp = ":0";

    char *argv[] = {"xkbcomp", "-w", "0", "-", (char *)disp, NULL};
    g_last_xkb_apply_ms = now_ms();
    run_argv(argv, xkb_text, NULL, 0);
    grab_f7(dpy);
}

static int get_caps_state(Display *dpy) {
    XkbStateRec st;
    memset(&st, 0, sizeof(st));
    if (XkbGetState(dpy, XkbUseCoreKbd, &st) == Success) {
        return (st.locked_mods & LockMask) != 0;
    }
    return 0;
}

static void set_caps_mod(Display *dpy, int on) {
    XkbLockModifiers(dpy, XkbUseCoreKbd, LockMask, on ? LockMask : 0);
    XSync(dpy, False);
}

static void set_i3_mode(const char *cmd) {
    char *argv[] = {"i3-msg", "-q", (char *)cmd, NULL};
    run_argv(argv, NULL, NULL, 0);
}

static void enter_locked(Display *dpy, int exit_i3_prompt) {
    g_locked = 1;
    g_prompt = 0;
    g_caps_on = 0;
    set_caps_mod(dpy, 0);
    apply_xkb(dpy, g_locked_xkb);
    set_caps_mod(dpy, 0);
    if (exit_i3_prompt) {
        set_i3_mode(MODE_DEFAULT_CMD);
    }
    write_state_and_notify();
}

static void enter_prompt(Display *dpy) {
    g_locked = 0;
    g_prompt = 1;
    apply_xkb(dpy, g_unlocked_xkb);
    g_caps_on = get_caps_state(dpy);
    write_state_and_notify();
    set_i3_mode(MODE_CAPS_CMD);
}

static void enter_active_on(Display *dpy) {
    g_locked = 0;
    g_prompt = 0;
    g_caps_on = 1;
    apply_xkb(dpy, g_unlocked_xkb);
    set_caps_mod(dpy, 1);
    write_state_and_notify();
}

static int is_key_down(Display *dpy, KeyCode kc) {
    char keys[32];
    XQueryKeymap(dpy, keys);
    return (keys[kc / 8] >> (kc % 8)) & 1;
}

static void handle_socket_cmd(Display *dpy, int sock_fd) {
    char buf[64];
    ssize_t n = recv(sock_fd, buf, sizeof(buf) - 1, 0);
    if (n <= 0) return;
    buf[n] = '\0';
    trim_ws(buf);

    if (strcmp(buf, "on") == 0) {
        enter_active_on(dpy);
    } else if (strcmp(buf, "lock") == 0 || strcmp(buf, "off") == 0) {
        enter_locked(dpy, 0);
    } else if (strcmp(buf, "f7-in-mode") == 0) {
        if (!g_holding_f7) {
            enter_locked(dpy, 1);
        }
    }
}

static Bool match_f7_key(Display *dpy, XEvent *ev, XPointer arg) {
    (void)dpy;
    KeyCode kc = *(KeyCode *)arg;
    return (ev->type == KeyPress || ev->type == KeyRelease) && ev->xkey.keycode == kc;
}

static void drain_f7_events(Display *dpy, KeyCode f7_kc) {
    XEvent ev;
    XSync(dpy, False);
    while (XCheckIfEvent(dpy, &ev, match_f7_key, (XPointer)&f7_kc)) {}
}

static void handle_f7_hold(Display *dpy, KeyCode f7_kc, int sock_fd) {
    g_holding_f7 = 1;
    int64_t t_start = now_ms();
    int long_triggered = 0;

    while (g_running) {
        if (!long_triggered && (now_ms() - t_start) >= HOLD_THRESHOLD_MS) {
            long_triggered = 1;
            enter_prompt(dpy);
        }

        if (!is_key_down(dpy, f7_kc)) {
            break;
        }

        struct pollfd fds[1];
        fds[0].fd = sock_fd;
        fds[0].events = POLLIN;
        if (poll(fds, 1, POLL_STEP_MS) > 0 && (fds[0].revents & POLLIN)) {
            handle_socket_cmd(dpy, sock_fd);
        }
    }

    drain_f7_events(dpy, f7_kc);
    g_holding_f7 = 0;

    if (!long_triggered) {
        enter_locked(dpy, g_prompt);
    }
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
                is_ours = (strncmp(name, "caps-guard", 10) == 0);
            }
            fclose(cf);
        }
        if (is_ours && kill((pid_t)old_pid, SIGTERM) == 0) {
            for (int i = 0; i < 25; i++) {
                if (kill((pid_t)old_pid, 0) != 0) break;
                struct timespec ts = {0, 20000000L};
                nanosleep(&ts, NULL);
            }
        }
    }
    fclose(f);
}

static int setup_socket(void) {
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(g_sock_path) >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", g_sock_path);

    unlink(g_sock_path);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int run_daemon(int replace) {
    if (replace) replace_previous_daemon();

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sigterm;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) {
        fprintf(stderr, "caps-guard: nao foi possivel abrir o DISPLAY\n");
        return 1;
    }
    XSetErrorHandler(x11_error_handler);

    int xkb_opcode = 0, xkb_ev_base = 0, xkb_err_base = 0;
    int major = XkbMajorVersion, minor = XkbMinorVersion;
    if (!XkbQueryExtension(dpy, &xkb_opcode, &xkb_ev_base, &xkb_err_base, &major, &minor)) {
        fprintf(stderr, "caps-guard: extensao XKB indisponivel\n");
        XCloseDisplay(dpy);
        return 1;
    }

    Bool detectable = False;
    XkbSetDetectableAutoRepeat(dpy, True, &detectable);
    XkbSelectEvents(dpy, XkbUseCoreKbd,
                    XkbStateNotifyMask | XkbNewKeyboardNotifyMask,
                    XkbStateNotifyMask | XkbNewKeyboardNotifyMask);

    int sock_fd = setup_socket();
    if (sock_fd < 0) {
        fprintf(stderr, "caps-guard: erro ao criar socket %s\n", g_sock_path);
        XCloseDisplay(dpy);
        return 1;
    }

    FILE *pf = fopen(g_pid_path, "w");
    if (pf) {
        fprintf(pf, "%ld\n", (long)getpid());
        fclose(pf);
    }

    build_keymaps();
    KeyCode f7_kc = grab_f7(dpy);
    enter_locked(dpy, 0);

    int x11_fd = ConnectionNumber(dpy);

    while (g_running) {
        while (XPending(dpy) > 0) {
            XEvent ev;
            XNextEvent(dpy, &ev);

            if (ev.type == KeyPress && ev.xkey.keycode == f7_kc) {
                handle_f7_hold(dpy, f7_kc, sock_fd);
            } else if (ev.type == xkb_ev_base) {
                XkbEvent *xev = (XkbEvent *)&ev;
                if (xev->any.xkb_type == XkbStateNotify) {
                    int new_caps = (xev->state.locked_mods & LockMask) != 0;
                    if (g_locked && new_caps) {
                        set_caps_mod(dpy, 0);
                        new_caps = 0;
                    }
                    if (new_caps != g_caps_on) {
                        g_caps_on = new_caps;
                        write_state_and_notify();
                    }
                } else if (xev->any.xkb_type == XkbNewKeyboardNotify) {
                    if ((xev->new_kbd.changed & XkbNKN_KeycodesMask) &&
                        (now_ms() - g_last_xkb_apply_ms) > XKB_SELF_COOLDOWN_MS) {
                        build_keymaps();
                        f7_kc = grab_f7(dpy);
                        apply_xkb(dpy, g_locked ? g_locked_xkb : g_unlocked_xkb);
                        if (g_locked) set_caps_mod(dpy, 0);
                    }
                }
            } else if (ev.type == MappingNotify) {
                XRefreshKeyboardMapping(&ev.xmapping);
                f7_kc = grab_f7(dpy);
            }
        }

        struct pollfd fds[2];
        fds[0].fd = x11_fd;
        fds[0].events = POLLIN;
        fds[1].fd = sock_fd;
        fds[1].events = POLLIN;

        int rc = poll(fds, 2, -1);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (fds[1].revents & POLLIN) {
            handle_socket_cmd(dpy, sock_fd);
        }
    }

    close(sock_fd);
    unlink(g_sock_path);
    unlink(g_pid_path);
    XCloseDisplay(dpy);
    return 0;
}

static int send_cmd(const char *cmd) {
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) return 1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(g_sock_path) >= sizeof(addr.sun_path)) {
        close(fd);
        return 1;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", g_sock_path);

    ssize_t sent = sendto(fd, cmd, strlen(cmd), 0, (struct sockaddr *)&addr, sizeof(addr));
    close(fd);
    return sent < 0 ? 1 : 0;
}

int main(int argc, char **argv) {
    init_paths();

    if (argc >= 2 && strcmp(argv[1], "daemon") == 0) {
        int replace = (argc >= 3 && strcmp(argv[2], "--replace") == 0);
        return run_daemon(replace);
    }
    if (argc >= 3 && strcmp(argv[1], "cmd") == 0) {
        return send_cmd(argv[2]);
    }

    fprintf(stderr, "Uso: %s daemon [--replace] | cmd <on|lock|f7-in-mode>\n", argv[0]);
    return 2;
}
