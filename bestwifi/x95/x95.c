/* win95wm.c
 *
 * Minimal Win95-like reparenting window manager for X11 (Xorg).
 * Single-file example in plain C using Xlib.
 *
 * Compile: gcc -std=c11 -O2 -Wall -Wextra -o win95wm win95wm.c -lX11
 *
 * WARNING: This is a simple demo. Running a custom WM can disrupt your session.
 * Test in a nested X (Xephyr) or a disposable environment.
 */

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>

#define TITLEBAR_HEIGHT 20
#define TASKBAR_HEIGHT 30
#define START_BUTTON_WIDTH 80
#define START_MENU_WIDTH 200
#define START_MENU_ITEM_HEIGHT 28

typedef struct Client {
    Window client;      /* the original client window */
    Window frame;       /* our frame window */
    Window title;       /* titlebar subwindow */
    int x, y, w, h;
    struct Client *next;
} Client;

Display *dpy;
int screen;
Window root;
int screen_w, screen_h;
Window taskbar;
Window start_button;
Window start_menu;
int start_menu_visible = 0;
Client *clients = NULL;
GC gc;
XFontStruct *fontinfo;

Atom WM_PROTOCOLS;
Atom WM_DELETE_WINDOW;

static void spawn_command(const char *cmd) {
    pid_t pid = fork();
    if (pid == 0) {
        /* child */
        setsid();
        execlp("sh", "sh", "-c", cmd, (char *)NULL);
        _exit(1);
    } else if (pid > 0) {
        /* parent: optionally wait for child to avoid zombies */
        int status;
        waitpid(pid, &status, WNOHANG);
    }
}

static void try_spawn_terminal() {
    /* Try common terminal commands */
    if (system("which x-terminal-emulator > /dev/null 2>&1") == 0) {
        spawn_command("x-terminal-emulator &");
    } else if (system("which gnome-terminal > /dev/null 2>&1") == 0) {
        spawn_command("gnome-terminal &");
    } else {
        spawn_command("xterm &");
    }
}

static void try_spawn_nautilus() {
    if (system("which nautilus > /dev/null 2>&1") == 0) {
        spawn_command("nautilus &");
    } else {
        /* fallback to file manager if nautilus not present */
        if (system("which xdg-open > /dev/null 2>&1") == 0) {
            spawn_command("xdg-open . &");
        }
    }
}

static Client *find_client(Window w) {
    for (Client *c = clients; c; c = c->next) {
        if (c->client == w || c->frame == w || c->title == w) return c;
    }
    return NULL;
}

static void add_client(Client *c) {
    c->next = clients;
    clients = c;
}

static void remove_client(Client *c) {
    Client **p = &clients;
    while (*p && *p != c) p = &(*p)->next;
    if (*p) *p = c->next;
}

static void draw_title(Client *c) {
    XSetForeground(dpy, gc, BlackPixel(dpy, screen));
    XFillRectangle(dpy, c->title, gc, 0, 0, c->w, TITLEBAR_HEIGHT);
    XSetForeground(dpy, gc, WhitePixel(dpy, screen));
    XDrawString(dpy, c->title, gc, 6, TITLEBAR_HEIGHT - 6,
                "Window", strlen("Window"));
}

static void reparent_map(Window w, XWindowAttributes *wa) {
    /* create frame and titlebar */
    Client *c = calloc(1, sizeof(Client));
    c->client = w;
    c->x = wa->x;
    c->y = wa->y;
    c->w = wa->width;
    c->h = wa->height;

    c->frame = XCreateSimpleWindow(dpy, root, c->x, c->y,
                                   c->w, c->h + TITLEBAR_HEIGHT,
                                   2, BlackPixel(dpy, screen),
                                   WhitePixel(dpy, screen));
    c->title = XCreateSimpleWindow(dpy, c->frame, 0, 0,
                                   c->w, TITLEBAR_HEIGHT,
                                   0, BlackPixel(dpy, screen),
                                   BlackPixel(dpy, screen));

    /* select events */
    XSelectInput(dpy, c->frame, SubstructureRedirectMask | SubstructureNotifyMask | ButtonPressMask | ButtonReleaseMask | ExposureMask);
    XSelectInput(dpy, c->title, ButtonPressMask | ButtonReleaseMask | ButtonMotionMask | ExposureMask);

    /* reparent client into frame */
    XAddToSaveSet(dpy, w);
    XReparentWindow(dpy, w, c->frame, 0, TITLEBAR_HEIGHT);

    /* map frame and client */
    XMapWindow(dpy, c->frame);
    XMapWindow(dpy, w);

    add_client(c);
    draw_title(c);
}

static void unmanage_client(Client *c) {
    if (!c) return;
    XUnmapWindow(dpy, c->frame);
    XReparentWindow(dpy, c->client, root, c->x, c->y);
    XRemoveFromSaveSet(dpy, c->client);
    XDestroyWindow(dpy, c->frame);
    remove_client(c);
    free(c);
}

static void handle_maprequest(XEvent *ev) {
    XMapRequestEvent *e = &ev->xmaprequest;
    XWindowAttributes wa;
    if (!XGetWindowAttributes(dpy, e->window, &wa)) return;
    /* ignore taskbar and start windows */
    if (e->window == taskbar || e->window == start_button || e->window == start_menu) {
        XMapWindow(dpy, e->window);
        return;
    }
    reparent_map(e->window, &wa);
}

static void handle_unmap(XEvent *ev) {
    XUnmapEvent *e = &ev->xunmap;
    Client *c = find_client(e->window);
    if (c && e->event == c->frame) {
        unmanage_client(c);
    } else if (c && e->window == c->client) {
        /* client unmapped: remove frame */
        unmanage_client(c);
    }
}

static void handle_destroy(XEvent *ev) {
    XDestroyWindowEvent *e = &ev->xdestroywindow;
    Client *c = find_client(e->window);
    if (c) unmanage_client(c);
}

static void handle_configurerequest(XEvent *ev) {
    XConfigureRequestEvent *e = &ev->xconfigurerequest;
    Client *c = find_client(e->window);
    if (!c) {
        XWindowChanges wc;
        wc.x = e->x; wc.y = e->y; wc.width = e->width; wc.height = e->height;
        wc.border_width = e->border_width; wc.sibling = e->above; wc.stack_mode = e->detail;
        XConfigureWindow(dpy, e->window, e->value_mask, &wc);
    } else {
        /* configure our frame */
        XMoveResizeWindow(dpy, c->frame, e->x, e->y, e->width, e->height + TITLEBAR_HEIGHT);
        XMoveResizeWindow(dpy, c->client, 0, TITLEBAR_HEIGHT, e->width, e->height);
        c->x = e->x; c->y = e->y; c->w = e->width; c->h = e->height;
        XResizeWindow(dpy, c->title, c->w, TITLEBAR_HEIGHT);
        draw_title(c);
    }
}

static void toggle_start_menu() {
    if (start_menu_visible) {
        XUnmapWindow(dpy, start_menu);
        start_menu_visible = 0;
    } else {
        XMapRaised(dpy, start_menu);
        start_menu_visible = 1;
    }
}

static void draw_taskbar() {
    XSetForeground(dpy, gc, BlackPixel(dpy, screen));
    XFillRectangle(dpy, taskbar, gc, 0, 0, screen_w, TASKBAR_HEIGHT);
    /* draw start button */
    XSetForeground(dpy, gc, WhitePixel(dpy, screen));
    XFillRectangle(dpy, start_button, gc, 0, 0, START_BUTTON_WIDTH, TASKBAR_HEIGHT);
    XSetForeground(dpy, gc, BlackPixel(dpy, screen));
    XDrawString(dpy, start_button, gc, 10, TASKBAR_HEIGHT - 10, "Start", 5);
    /* draw a simple clock placeholder on right */
    char clockbuf[64];
    snprintf(clockbuf, sizeof(clockbuf), "Win95WM");
    XDrawString(dpy, taskbar, gc, screen_w - 100, TASKBAR_HEIGHT - 10, clockbuf, strlen(clockbuf));
}

static void draw_start_menu() {
    XSetForeground(dpy, gc, WhitePixel(dpy, screen));
    XFillRectangle(dpy, start_menu, gc, 0, 0, START_MENU_WIDTH, START_MENU_ITEM_HEIGHT * 2);
    XSetForeground(dpy, gc, BlackPixel(dpy, screen));
    XDrawString(dpy, start_menu, gc, 8, START_MENU_ITEM_HEIGHT - 8, "Files", 5);
    XDrawString(dpy, start_menu, gc, 8, START_MENU_ITEM_HEIGHT * 2 - 8, "Terminal", 8);
}

static void handle_buttonpress(XEvent *ev) {
    XButtonEvent *e = &ev->xbutton;
    if (e->window == start_button) {
        toggle_start_menu();
    } else if (e->window == start_menu) {
        int y = e->y;
        if (y < START_MENU_ITEM_HEIGHT) {
            /* Files */
            try_spawn_nautilus();
            toggle_start_menu();
        } else if (y < START_MENU_ITEM_HEIGHT * 2) {
            /* Terminal */
            try_spawn_terminal();
            toggle_start_menu();
        }
    } else {
        Client *c = find_client(e->window);
        if (!c) return;
        if (e->window == c->title) {
            /* start moving */
            int start_x = e->x_root;
            int start_y = e->y_root;
            int orig_x = c->x;
            int orig_y = c->y;
            XEvent ev2;
            int moving = 1;
            while (moving && XNextEvent(dpy, &ev2) == 0) {
                if (ev2.type == MotionNotify) {
                    XMotionEvent *me = (XMotionEvent*)&ev2;
                    int dx = me->x_root - start_x;
                    int dy = me->y_root - start_y;
                    XMoveWindow(dpy, c->frame, orig_x + dx, orig_y + dy);
                    c->x = orig_x + dx;
                    c->y = orig_y + dy;
                } else if (ev2.type == ButtonRelease) {
                    moving = 0;
                }
            }
        } else {
            /* click on client or frame: focus */
            XSetInputFocus(dpy, c->client, RevertToPointerRoot, CurrentTime);
            XRaiseWindow(dpy, c->frame);
        }
    }
}

static void handle_expose(XEvent *ev) {
    XExposeEvent *e = &ev->xexpose;
    if (e->window == taskbar || e->window == start_button) {
        draw_taskbar();
    } else if (e->window == start_menu) {
        draw_start_menu();
    } else {
        Client *c = find_client(e->window);
        if (c && e->window == c->title) draw_title(c);
    }
}

static void setup_taskbar() {
    taskbar = XCreateSimpleWindow(dpy, root, 0, screen_h - TASKBAR_HEIGHT,
                                  screen_w, TASKBAR_HEIGHT, 0,
                                  BlackPixel(dpy, screen), BlackPixel(dpy, screen));
    start_button = XCreateSimpleWindow(dpy, taskbar, 2, 2,
                                       START_BUTTON_WIDTH, TASKBAR_HEIGHT - 4,
                                       1, WhitePixel(dpy, screen), WhitePixel(dpy, screen));
    start_menu = XCreateSimpleWindow(dpy, root, 2, screen_h - TASKBAR_HEIGHT - (START_MENU_ITEM_HEIGHT * 2),
                                     START_MENU_WIDTH, START_MENU_ITEM_HEIGHT * 2,
                                     1, BlackPixel(dpy, screen), WhitePixel(dpy, screen));

    XSelectInput(dpy, taskbar, ExposureMask);
    XSelectInput(dpy, start_button, ButtonPressMask | ExposureMask);
    XSelectInput(dpy, start_menu, ButtonPressMask | ExposureMask);

    XMapWindow(dpy, taskbar);
    XMapWindow(dpy, start_button);
    /* start_menu initially hidden */
    start_menu_visible = 0;
    draw_taskbar();
    draw_start_menu();
}

static void wm_cleanup(int sig) {
    /* restore windows */
    Client *c = clients;
    while (c) {
        XReparentWindow(dpy, c->client, root, c->x, c->y);
        XMapWindow(dpy, c->client);
        c = c->next;
    }
    XCloseDisplay(dpy);
    exit(0);
}

int main(void) {
    dpy = XOpenDisplay(NULL);
    if (!dpy) {
        fprintf(stderr, "Cannot open display\n");
        return 1;
    }
    screen = DefaultScreen(dpy);
    root = RootWindow(dpy, screen);
    screen_w = DisplayWidth(dpy, screen);
    screen_h = DisplayHeight(dpy, screen);

    /* basic GC and font */
    gc = XCreateGC(dpy, root, 0, NULL);
    fontinfo = XLoadQueryFont(dpy, "fixed");
    if (fontinfo) XSetFont(dpy, gc, fontinfo->fid);

    /* atoms */
    WM_PROTOCOLS = XInternAtom(dpy, "WM_PROTOCOLS", False);
    WM_DELETE_WINDOW = XInternAtom(dpy, "WM_DELETE_WINDOW", False);

    /* select for substructure redirect on root */
    XSelectInput(dpy, root, SubstructureRedirectMask | SubstructureNotifyMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask);

    /* setup taskbar and start menu */
    setup_taskbar();

    /* handle existing mapped windows: reparent them */
    Window returned_root, returned_parent;
    Window *children;
    unsigned int nchildren;
    if (XQueryTree(dpy, root, &returned_root, &returned_parent, &children, &nchildren)) {
        for (unsigned int i = 0; i < nchildren; ++i) {
            Window w = children[i];
            if (w == taskbar || w == start_button || w == start_menu) continue;
            XWindowAttributes wa;
            if (!XGetWindowAttributes(dpy, w, &wa)) continue;
            if (wa.map_state == IsViewable) {
                reparent_map(w, &wa);
            }
        }
        if (children) XFree(children);
    }

    /* handle signals to cleanup */
    signal(SIGINT, wm_cleanup);
    signal(SIGTERM, wm_cleanup);

    /* main event loop */
    XEvent ev;
    while (1) {
        XNextEvent(dpy, &ev);
        switch (ev.type) {
            case MapRequest:
                handle_maprequest(&ev);
                break;
            case UnmapNotify:
                handle_unmap(&ev);
                break;
            case DestroyNotify:
                handle_destroy(&ev);
                break;
            case ConfigureRequest:
                handle_configurerequest(&ev);
                break;
            case ButtonPress:
                handle_buttonpress(&ev);
                break;
            case Expose:
                handle_expose(&ev);
                break;
            default:
                /* ignore other events */
                break;
        }
    }

    XCloseDisplay(dpy);
    return 0;
}
