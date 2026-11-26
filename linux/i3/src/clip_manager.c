/*
 * clip_manager.c -- Gerenciador persistente de clipboard X11 e CLI copy/paste.
 *
 * Modos de uso:
 *   clip-manager daemon [--replace]
 *       Mantem CLIPBOARD persistente mesmo apos fechar a janela de origem
 *       (via XFixes + protocolo CLIPBOARD_MANAGER/SAVE_TARGETS) e aceita
 *       gravacoes diretas via socket Unix para uso pelo Neovim/scripts.
 *
 *   clip-manager copy [clipboard|primary]
 *       Le stdin e grava na selecao X11 (via daemon ou fallback standalone).
 *
 *   clip-manager paste [clipboard|primary]
 *       Le a selecao X11 (UTF8_STRING/STRING, inclusive INCR) e imprime em stdout.
 */

#define _POSIX_C_SOURCE 200809L

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/extensions/Xfixes.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MAX_CLIP_BYTES (16 * 1024 * 1024)
#define INCR_THRESHOLD (128 * 1024)
#define FETCH_TIMEOUT_MS 500

typedef struct {
    char *data;
    size_t len;
    Time timestamp;
    int owned;
} SelectionBuf;

typedef struct IncrTransfer {
    Window requestor;
    Atom property;
    Atom target;
    size_t offset;
    char *data;
    size_t len;
    int active;
} IncrTransfer;

static volatile sig_atomic_t g_running = 1;

static char g_sock_path[256];
static char g_pid_path[256];

static Atom a_clipboard;
static Atom a_primary;
static Atom a_clipboard_mgr;
static Atom a_save_targets;
static Atom a_targets;
static Atom a_timestamp;
static Atom a_utf8;
static Atom a_text;
static Atom a_text_plain;
static Atom a_text_plain_utf8;
static Atom a_incr;
static Atom a_prop;

static SelectionBuf g_clip = {0};
static SelectionBuf g_prim = {0};
static IncrTransfer g_incr_tx[8];

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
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

static void init_paths(void) {
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt || rt[0] == '\0' || access(rt, W_OK | X_OK) != 0) {
        rt = "/tmp";
    }
    unsigned long uid = (unsigned long)getuid();
    snprintf(g_sock_path, sizeof(g_sock_path), "%s/i3-clip-manager-%lu.sock", rt, uid);
    snprintf(g_pid_path, sizeof(g_pid_path), "%s/i3-clip-manager-%lu.pid", rt, uid);
}

static void init_atoms(Display *dpy) {
    a_clipboard = XInternAtom(dpy, "CLIPBOARD", False);
    a_primary = XA_PRIMARY;
    a_clipboard_mgr = XInternAtom(dpy, "CLIPBOARD_MANAGER", False);
    a_save_targets = XInternAtom(dpy, "SAVE_TARGETS", False);
    a_targets = XInternAtom(dpy, "TARGETS", False);
    a_timestamp = XInternAtom(dpy, "TIMESTAMP", False);
    a_utf8 = XInternAtom(dpy, "UTF8_STRING", False);
    a_text = XInternAtom(dpy, "TEXT", False);
    a_text_plain = XInternAtom(dpy, "text/plain", False);
    a_text_plain_utf8 = XInternAtom(dpy, "text/plain;charset=utf-8", False);
    a_incr = XInternAtom(dpy, "INCR", False);
    a_prop = XInternAtom(dpy, "I3_CLIP_PROP", False);
}

static int write_all_fd(int fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static int read_all_stdin(char **out_buf, size_t *out_len) {
    size_t cap = 4096;
    size_t len = 0;
    char *buf = malloc(cap);
    if (!buf) return -1;

    for (;;) {
        if (len == cap) {
            if (cap >= MAX_CLIP_BYTES) break;
            size_t new_cap = cap * 2;
            if (new_cap > MAX_CLIP_BYTES) new_cap = MAX_CLIP_BYTES;
            char *nb = realloc(buf, new_cap);
            if (!nb) {
                free(buf);
                return -1;
            }
            buf = nb;
            cap = new_cap;
        }
        ssize_t n = read(STDIN_FILENO, buf + len, cap - len);
        if (n < 0) {
            if (errno == EINTR) continue;
            free(buf);
            return -1;
        }
        if (n == 0) break;
        len += (size_t)n;
    }

    *out_buf = buf;
    *out_len = len;
    return 0;
}

static void set_sel_buf(SelectionBuf *sb, const char *data, size_t len, Time ts) {
    char *copy = NULL;
    if (len > 0) {
        copy = malloc(len);
        if (!copy) return;
        memcpy(copy, data, len);
    }
    free(sb->data);
    sb->data = copy;
    sb->len = len;
    sb->timestamp = ts;
}

static void send_selection_notify(Display *dpy, const XSelectionRequestEvent *req, Atom prop) {
    XSelectionEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = SelectionNotify;
    ev.requestor = req->requestor;
    ev.selection = req->selection;
    ev.target = req->target;
    ev.property = prop;
    ev.time = req->time;
    XSendEvent(dpy, req->requestor, False, 0, (XEvent *)&ev);
    XFlush(dpy);
}

static void start_incr_tx(Display *dpy, const XSelectionRequestEvent *req, const SelectionBuf *sb) {
    int slot = -1;
    for (int i = 0; i < (int)(sizeof(g_incr_tx) / sizeof(g_incr_tx[0])); i++) {
        if (!g_incr_tx[i].active) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        send_selection_notify(dpy, req, None);
        return;
    }

    char *copy = malloc(sb->len);
    if (!copy) {
        send_selection_notify(dpy, req, None);
        return;
    }
    memcpy(copy, sb->data, sb->len);

    g_incr_tx[slot].requestor = req->requestor;
    g_incr_tx[slot].property = req->property;
    g_incr_tx[slot].target = req->target;
    g_incr_tx[slot].offset = 0;
    g_incr_tx[slot].data = copy;
    g_incr_tx[slot].len = sb->len;
    g_incr_tx[slot].active = 1;

    XSelectInput(dpy, req->requestor, PropertyChangeMask);
    unsigned long total = (unsigned long)sb->len;
    XChangeProperty(dpy, req->requestor, req->property, a_incr, 32, PropModeReplace,
                    (unsigned char *)&total, 1);
    send_selection_notify(dpy, req, req->property);
}

static void handle_incr_property_notify(Display *dpy, const XPropertyEvent *ev) {
    if (ev->state != PropertyDelete) return;
    for (int i = 0; i < (int)(sizeof(g_incr_tx) / sizeof(g_incr_tx[0])); i++) {
        IncrTransfer *tx = &g_incr_tx[i];
        if (!tx->active || tx->requestor != ev->window || tx->property != ev->atom) continue;

        if (tx->offset >= tx->len) {
            XChangeProperty(dpy, tx->requestor, tx->property, tx->target, 8,
                            PropModeReplace, (const unsigned char *)"", 0);
            free(tx->data);
            tx->data = NULL;
            tx->active = 0;
        } else {
            size_t chunk = tx->len - tx->offset;
            if (chunk > INCR_THRESHOLD) chunk = INCR_THRESHOLD;
            XChangeProperty(dpy, tx->requestor, tx->property, tx->target, 8,
                            PropModeReplace, (const unsigned char *)(tx->data + tx->offset),
                            (int)chunk);
            tx->offset += chunk;
        }
        XFlush(dpy);
        break;
    }
}

static void serve_selection_request(Display *dpy, const XSelectionRequestEvent *req,
                                    const SelectionBuf *sb) {
    Atom prop = (req->property != None) ? req->property : req->target;

    if (req->target == a_targets) {
        Atom supported[] = {
            a_targets,
            a_timestamp,
            a_utf8,
            XA_STRING,
            a_text,
            a_text_plain_utf8,
            a_text_plain,
        };
        XChangeProperty(dpy, req->requestor, prop, XA_ATOM, 32, PropModeReplace,
                        (const unsigned char *)supported,
                        (int)(sizeof(supported) / sizeof(supported[0])));
        send_selection_notify(dpy, req, prop);
        return;
    }

    if (req->target == a_timestamp) {
        unsigned long ts = (unsigned long)sb->timestamp;
        XChangeProperty(dpy, req->requestor, prop, XA_INTEGER, 32, PropModeReplace,
                        (const unsigned char *)&ts, 1);
        send_selection_notify(dpy, req, prop);
        return;
    }

    Atom out_type = None;
    if (req->target == a_utf8 || req->target == a_text) {
        out_type = a_utf8;
    } else if (req->target == a_text_plain_utf8 || req->target == a_text_plain) {
        out_type = req->target;
    } else if (req->target == XA_STRING) {
        out_type = XA_STRING;
    } else {
        send_selection_notify(dpy, req, None);
        return;
    }

    if (!sb->data && sb->len == 0) {
        XChangeProperty(dpy, req->requestor, prop, out_type, 8, PropModeReplace,
                        (const unsigned char *)"", 0);
        send_selection_notify(dpy, req, prop);
        return;
    }

    if (sb->len > INCR_THRESHOLD && req->property != None) {
        start_incr_tx(dpy, req, sb);
        return;
    }

    XChangeProperty(dpy, req->requestor, prop, out_type, 8, PropModeReplace,
                    (const unsigned char *)(sb->data ? sb->data : ""), (int)sb->len);
    send_selection_notify(dpy, req, prop);
}

static int read_window_prop_bytes(Display *dpy, Window win, Atom prop, Atom *actual_type,
                                  char **out_data, size_t *out_len) {
    Atom type = None;
    int fmt = 0;
    unsigned long nitems = 0;
    unsigned long bytes_after = 0;
    unsigned char *raw = NULL;

    if (XGetWindowProperty(dpy, win, prop, 0, MAX_CLIP_BYTES / 4, True, AnyPropertyType,
                           &type, &fmt, &nitems, &bytes_after, &raw) != Success) {
        return -1;
    }
    *actual_type = type;
    if (type == None || fmt != 8 || !raw) {
        if (raw) XFree(raw);
        *out_data = NULL;
        *out_len = 0;
        return 0;
    }

    char *buf = NULL;
    if (nitems > 0) {
        buf = malloc(nitems);
        if (buf) memcpy(buf, raw, nitems);
    }
    XFree(raw);
    *out_data = buf;
    *out_len = (size_t)nitems;
    return 0;
}

typedef struct {
    Window win;
    Atom selection;
    Atom target;
} SelWaitPredArg;

static Bool match_sel_notify(Display *dpy, XEvent *ev, XPointer arg) {
    (void)dpy;
    SelWaitPredArg *a = (SelWaitPredArg *)arg;
    return ev->type == SelectionNotify && ev->xselection.requestor == a->win &&
           ev->xselection.selection == a->selection && ev->xselection.target == a->target;
}

static Bool match_sel_req(Display *dpy, XEvent *ev, XPointer arg) {
    (void)dpy;
    (void)arg;
    return ev->type == SelectionRequest || ev->type == PropertyNotify;
}

static Bool match_incr_prop(Display *dpy, XEvent *ev, XPointer arg) {
    (void)dpy;
    SelWaitPredArg *a = (SelWaitPredArg *)arg;
    if (ev->type == PropertyNotify && ev->xproperty.window == a->win &&
        ev->xproperty.atom == a->target && ev->xproperty.state == PropertyNewValue) {
        return True;
    }
    return ev->type == SelectionRequest;
}

static int wait_for_selection_notify(Display *dpy, Window win, Atom selection, Atom target,
                                     XSelectionEvent *out_ev,
                                     void (*req_cb)(Display *, const XSelectionRequestEvent *)) {
    int xfd = ConnectionNumber(dpy);
    int64_t deadline = now_ms() + FETCH_TIMEOUT_MS;
    SelWaitPredArg arg = {.win = win, .selection = selection, .target = target};

    while (now_ms() < deadline) {
        XEventsQueued(dpy, QueuedAfterReading);
        XEvent ev;
        if (XCheckIfEvent(dpy, &ev, match_sel_notify, (XPointer)&arg)) {
            *out_ev = ev.xselection;
            return 0;
        }
        while (XCheckIfEvent(dpy, &ev, match_sel_req, NULL)) {
            if (ev.type == SelectionRequest && req_cb) {
                req_cb(dpy, &ev.xselectionrequest);
            } else if (ev.type == PropertyNotify) {
                handle_incr_property_notify(dpy, &ev.xproperty);
            }
        }
        int rem = (int)(deadline - now_ms());
        if (rem <= 0) break;
        struct pollfd pfd = {.fd = xfd, .events = POLLIN};
        poll(&pfd, 1, rem);
    }
    return -1;
}

static int targets_has_text(Display *dpy, Window win, Atom prop) {
    Atom type = None;
    int fmt = 0;
    unsigned long nitems = 0;
    unsigned long bytes_after = 0;
    unsigned char *raw = NULL;

    if (XGetWindowProperty(dpy, win, prop, 0, 1024, True, AnyPropertyType,
                           &type, &fmt, &nitems, &bytes_after, &raw) != Success) {
        return 1;
    }
    if (!raw || fmt != 32 || type != XA_ATOM) {
        if (raw) XFree(raw);
        return 1;
    }
    Atom *atoms = (Atom *)raw;
    int ok = 0;
    for (unsigned long i = 0; i < nitems; i++) {
        if (atoms[i] == a_utf8 || atoms[i] == XA_STRING || atoms[i] == a_text ||
            atoms[i] == a_text_plain || atoms[i] == a_text_plain_utf8) {
            ok = 1;
            break;
        }
    }
    XFree(raw);
    return ok;
}

static int read_incr_selection(Display *dpy, Window win, Atom prop,
                               char **out_data, size_t *out_len,
                               void (*req_cb)(Display *, const XSelectionRequestEvent *)) {
    size_t cap = 65536;
    size_t total = 0;
    char *buf = malloc(cap);
    if (!buf) return -1;

    int xfd = ConnectionNumber(dpy);
    int64_t deadline = now_ms() + 3000;
    SelWaitPredArg arg = {.win = win, .selection = None, .target = prop};

    while (now_ms() < deadline) {
        XEventsQueued(dpy, QueuedAfterReading);
        XEvent ev;
        while (XCheckIfEvent(dpy, &ev, match_incr_prop, (XPointer)&arg)) {
            if (ev.type == PropertyNotify && ev.xproperty.window == win &&
                ev.xproperty.atom == prop && ev.xproperty.state == PropertyNewValue) {
                Atom type = None;
                char *chunk = NULL;
                size_t clen = 0;
                if (read_window_prop_bytes(dpy, win, prop, &type, &chunk, &clen) != 0) {
                    free(buf);
                    return -1;
                }
                if (clen == 0) {
                    free(chunk);
                    *out_data = buf;
                    *out_len = total;
                    return 0;
                }
                if (total + clen > MAX_CLIP_BYTES) {
                    free(chunk);
                    free(buf);
                    return -1;
                }
                while (total + clen > cap) {
                    cap *= 2;
                    char *nb = realloc(buf, cap);
                    if (!nb) {
                        free(chunk);
                        free(buf);
                        return -1;
                    }
                    buf = nb;
                }
                memcpy(buf + total, chunk, clen);
                total += clen;
                free(chunk);
                deadline = now_ms() + 3000;
            } else if (ev.type == SelectionRequest && req_cb) {
                req_cb(dpy, &ev.xselectionrequest);
            }
        }
        int rem = (int)(deadline - now_ms());
        if (rem <= 0) break;
        struct pollfd pfd = {.fd = xfd, .events = POLLIN};
        poll(&pfd, 1, rem);
    }

    free(buf);
    return -1;
}

static int fetch_selection_text(Display *dpy, Window win, Atom selection,
                                char **out_data, size_t *out_len,
                                void (*req_cb)(Display *, const XSelectionRequestEvent *)) {
    if (XGetSelectionOwner(dpy, selection) == None) return -1;

    XDeleteProperty(dpy, win, a_prop);
    XConvertSelection(dpy, selection, a_targets, a_prop, win, CurrentTime);
    XFlush(dpy);

    XSelectionEvent ev;
    if (wait_for_selection_notify(dpy, win, selection, a_targets, &ev, req_cb) == 0 &&
        ev.property != None) {
        if (!targets_has_text(dpy, win, ev.property)) {
            return -1;
        }
    }

    Atom tries[2] = {a_utf8, XA_STRING};
    for (int i = 0; i < 2; i++) {
        XDeleteProperty(dpy, win, a_prop);
        XConvertSelection(dpy, selection, tries[i], a_prop, win, CurrentTime);
        XFlush(dpy);

        if (wait_for_selection_notify(dpy, win, selection, tries[i], &ev, req_cb) != 0) continue;
        if (ev.property == None) continue;

        Atom actual_type = None;
        char *data = NULL;
        size_t len = 0;
        if (read_window_prop_bytes(dpy, win, ev.property, &actual_type, &data, &len) != 0) {
            continue;
        }
        if (actual_type == a_incr) {
            free(data);
            return read_incr_selection(dpy, win, ev.property, out_data, out_len, req_cb);
        }
        if (actual_type != None) {
            *out_data = data;
            *out_len = len;
            return 0;
        }
        free(data);
    }

    return -1;
}

static void daemon_req_dispatch(Display *dpy, const XSelectionRequestEvent *req) {
    if (req->selection == a_clipboard && g_clip.owned) {
        serve_selection_request(dpy, req, &g_clip);
        return;
    }
    if (req->selection == a_primary && g_prim.owned) {
        serve_selection_request(dpy, req, &g_prim);
        return;
    }
    send_selection_notify(dpy, req, None);
}

static void cache_clipboard_from_owner(Display *dpy, Window win) {
    char *data = NULL;
    size_t len = 0;
    if (fetch_selection_text(dpy, win, a_clipboard, &data, &len, daemon_req_dispatch) == 0) {
        set_sel_buf(&g_clip, data, len, CurrentTime);
        free(data);
    } else {
        set_sel_buf(&g_clip, "", 0, CurrentTime);
    }
}

static void claim_clipboard(Display *dpy, Window win) {
    if (!g_clip.data && g_clip.len == 0) return;
    XSetSelectionOwner(dpy, a_clipboard, win, CurrentTime);
    g_clip.owned = (XGetSelectionOwner(dpy, a_clipboard) == win);
    XFlush(dpy);
}

static void handle_clipboard_mgr_request(Display *dpy, Window win, const XSelectionRequestEvent *req) {
    Atom prop = (req->property != None) ? req->property : req->target;

    if (req->target == a_targets) {
        Atom supported[] = {a_targets, a_save_targets};
        XChangeProperty(dpy, req->requestor, prop, XA_ATOM, 32, PropModeReplace,
                        (const unsigned char *)supported, 2);
        send_selection_notify(dpy, req, prop);
        return;
    }

    if (req->target == a_save_targets) {
        Window owner = XGetSelectionOwner(dpy, a_clipboard);
        if (owner != None && owner != win) {
            cache_clipboard_from_owner(dpy, win);
            claim_clipboard(dpy, win);
        }
        XChangeProperty(dpy, req->requestor, prop, XA_ATOM, 32, PropModeReplace, NULL, 0);
        send_selection_notify(dpy, req, prop);
        return;
    }

    send_selection_notify(dpy, req, None);
}

static void handle_daemon_socket(Display *dpy, Window win, int srv_fd) {
    int cfd = accept(srv_fd, NULL, NULL);
    if (cfd < 0) return;

    struct timeval tv = {.tv_sec = 0, .tv_usec = 500000};
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    char hdr[64];
    size_t hlen = 0;
    int newlines = 0;
    while (hlen + 1 < sizeof(hdr) && newlines < 2) {
        char ch;
        ssize_t n = read(cfd, &ch, 1);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        hdr[hlen++] = ch;
        if (ch == '\n') newlines++;
    }
    hdr[hlen] = '\0';

    int sel_id = 0;
    unsigned long data_len = 0;
    if (newlines < 2 || sscanf(hdr, "%d\n%lu\n", &sel_id, &data_len) != 2 ||
        data_len > MAX_CLIP_BYTES) {
        close(cfd);
        return;
    }

    char *data = NULL;
    if (data_len > 0) {
        data = malloc(data_len);
        if (!data) {
            close(cfd);
            return;
        }
        size_t got = 0;
        while (got < data_len) {
            ssize_t n = read(cfd, data + got, data_len - got);
            if (n < 0) {
                if (errno == EINTR) continue;
                free(data);
                close(cfd);
                return;
            }
            if (n == 0) {
                free(data);
                close(cfd);
                return;
            }
            got += (size_t)n;
        }
    }

    Atom sel = (sel_id == 1) ? a_primary : a_clipboard;
    SelectionBuf *sb = (sel_id == 1) ? &g_prim : &g_clip;
    set_sel_buf(sb, data ? data : "", data_len, CurrentTime);
    free(data);

    XSetSelectionOwner(dpy, sel, win, CurrentTime);
    sb->owned = (XGetSelectionOwner(dpy, sel) == win);
    XFlush(dpy);

    write_all_fd(cfd, "OK\n", 3);
    close(cfd);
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
                is_ours = (strncmp(name, "clip-manager", 12) == 0);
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

static int setup_listen_socket(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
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
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 8) != 0) {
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
    sa.sa_handler = handle_sig;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) {
        fprintf(stderr, "clip-manager: nao foi possivel abrir DISPLAY\n");
        return 1;
    }
    XSetErrorHandler(x11_err);
    init_atoms(dpy);

    int xfixes_ev = 0, xfixes_err = 0;
    int has_xfixes = XFixesQueryExtension(dpy, &xfixes_ev, &xfixes_err);

    Window root = DefaultRootWindow(dpy);
    Window win = XCreateSimpleWindow(dpy, root, 0, 0, 1, 1, 0, 0, 0);
    XSelectInput(dpy, win, PropertyChangeMask);

    if (has_xfixes) {
        XFixesSelectSelectionInput(
            dpy, root, a_clipboard,
            XFixesSetSelectionOwnerNotifyMask | XFixesSelectionWindowDestroyNotifyMask |
                XFixesSelectionClientCloseNotifyMask);
    }

    if (XGetSelectionOwner(dpy, a_clipboard_mgr) == None) {
        XSetSelectionOwner(dpy, a_clipboard_mgr, win, CurrentTime);
    }

    int srv_fd = setup_listen_socket();
    if (srv_fd < 0) {
        fprintf(stderr, "clip-manager: falha ao abrir socket %s\n", g_sock_path);
        XCloseDisplay(dpy);
        return 1;
    }

    FILE *pf = fopen(g_pid_path, "w");
    if (pf) {
        fprintf(pf, "%ld\n", (long)getpid());
        fclose(pf);
    }

    if (XGetSelectionOwner(dpy, a_clipboard) != None) {
        cache_clipboard_from_owner(dpy, win);
    }

    int xfd = ConnectionNumber(dpy);
    while (g_running) {
        while (XPending(dpy) > 0) {
            XEvent ev;
            XNextEvent(dpy, &ev);

            if (ev.type == SelectionRequest) {
                if (ev.xselectionrequest.selection == a_clipboard_mgr) {
                    handle_clipboard_mgr_request(dpy, win, &ev.xselectionrequest);
                } else {
                    daemon_req_dispatch(dpy, &ev.xselectionrequest);
                }
            } else if (ev.type == SelectionClear) {
                if (ev.xselectionclear.selection == a_clipboard) g_clip.owned = 0;
                if (ev.xselectionclear.selection == a_primary) g_prim.owned = 0;
            } else if (ev.type == PropertyNotify) {
                handle_incr_property_notify(dpy, &ev.xproperty);
            } else if (has_xfixes && ev.type == xfixes_ev + XFixesSelectionNotify) {
                XFixesSelectionNotifyEvent *sev = (XFixesSelectionNotifyEvent *)&ev;
                if (sev->selection != a_clipboard) continue;
                if (sev->subtype == XFixesSetSelectionOwnerNotify) {
                    if (sev->owner == win) continue;
                    if (sev->owner == None) {
                        claim_clipboard(dpy, win);
                    } else {
                        g_clip.owned = 0;
                        cache_clipboard_from_owner(dpy, win);
                    }
                } else {
                    if (sev->owner != win) {
                        claim_clipboard(dpy, win);
                    }
                }
            }
        }

        struct pollfd fds[2];
        fds[0].fd = xfd;
        fds[0].events = POLLIN;
        fds[1].fd = srv_fd;
        fds[1].events = POLLIN;

        int rc = poll(fds, 2, -1);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (fds[1].revents & POLLIN) {
            handle_daemon_socket(dpy, win, srv_fd);
        }
    }

    close(srv_fd);
    unlink(g_sock_path);
    unlink(g_pid_path);
    free(g_clip.data);
    free(g_prim.data);
    XCloseDisplay(dpy);
    return 0;
}

static int try_daemon_copy(int sel_id, const char *data, size_t len) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(g_sock_path) >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", g_sock_path);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }

    char hdr[64];
    int hlen = snprintf(hdr, sizeof(hdr), "%d\n%zu\n", sel_id, len);
    if (write_all_fd(fd, hdr, (size_t)hlen) != 0 ||
        (len > 0 && write_all_fd(fd, data, len) != 0)) {
        close(fd);
        return -1;
    }

    char ack[16] = {0};
    ssize_t n = read(fd, ack, sizeof(ack) - 1);
    close(fd);
    return (n > 0 && strncmp(ack, "OK", 2) == 0) ? 0 : -1;
}

static int run_copy(int sel_id) {
    char *data = NULL;
    size_t len = 0;
    if (read_all_stdin(&data, &len) != 0) return 1;

    if (try_daemon_copy(sel_id, data, len) == 0) {
        free(data);
        return 0;
    }

    /* Fallback standalone caso o daemon ainda nao esteja rodando */
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) {
        free(data);
        return 1;
    }
    XSetErrorHandler(x11_err);
    init_atoms(dpy);
    Atom sel = (sel_id == 1) ? a_primary : a_clipboard;

    pid_t pid = fork();
    if (pid < 0) {
        free(data);
        XCloseDisplay(dpy);
        return 1;
    }
    if (pid > 0) {
        free(data);
        return 0;
    }

    /* Filho fecha descritores e recria conexao limpa ao X11 para servir selecao */
    setsid();
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        dup2(devnull, STDIN_FILENO);
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
        if (devnull > STDERR_FILENO) close(devnull);
    }
    XCloseDisplay(dpy);
    dpy = XOpenDisplay(NULL);
    if (!dpy) _exit(1);
    XSetErrorHandler(x11_err);
    init_atoms(dpy);

    Window win = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), 0, 0, 1, 1, 0, 0, 0);
    SelectionBuf sb = {.data = data, .len = len, .timestamp = CurrentTime, .owned = 1};
    XSetSelectionOwner(dpy, sel, win, CurrentTime);
    XFlush(dpy);
    if (XGetSelectionOwner(dpy, sel) != win) _exit(1);

    for (;;) {
        XEvent ev;
        XNextEvent(dpy, &ev);
        if (ev.type == SelectionRequest && ev.xselectionrequest.selection == sel) {
            serve_selection_request(dpy, &ev.xselectionrequest, &sb);
        } else if (ev.type == SelectionClear && ev.xselectionclear.selection == sel) {
            break;
        } else if (ev.type == PropertyNotify) {
            handle_incr_property_notify(dpy, &ev.xproperty);
        }
    }
    free(sb.data);
    XCloseDisplay(dpy);
    return 0;
}

static int run_paste(int sel_id) {
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) return 1;
    XSetErrorHandler(x11_err);
    init_atoms(dpy);

    Atom sel = (sel_id == 1) ? a_primary : a_clipboard;
    Window win = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), 0, 0, 1, 1, 0, 0, 0);
    XSelectInput(dpy, win, PropertyChangeMask);

    char *data = NULL;
    size_t len = 0;
    if (fetch_selection_text(dpy, win, sel, &data, &len, NULL) == 0 && data && len > 0) {
        write_all_fd(STDOUT_FILENO, data, len);
        free(data);
    }

    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 0;
}

static int parse_sel(const char *arg) {
    if (!arg) return 0;
    if (strcmp(arg, "primary") == 0 || strcmp(arg, "p") == 0) return 1;
    return 0;
}

int main(int argc, char **argv) {
    init_paths();

    if (argc >= 2 && strcmp(argv[1], "daemon") == 0) {
        int replace = (argc >= 3 && strcmp(argv[2], "--replace") == 0);
        return run_daemon(replace);
    }
    if (argc >= 2 && strcmp(argv[1], "copy") == 0) {
        return run_copy(parse_sel(argc >= 3 ? argv[2] : NULL));
    }
    if (argc >= 2 && strcmp(argv[1], "paste") == 0) {
        return run_paste(parse_sel(argc >= 3 ? argv[2] : NULL));
    }

    fprintf(stderr, "Uso: %s daemon [--replace] | copy [clipboard|primary] | paste [clipboard|primary]\n",
            argv[0]);
    return 2;
}
