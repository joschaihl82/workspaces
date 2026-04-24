/* digsim_bus64.c
   Digitalschaltungssimulator mit X11
   Verkettete Listen, 64-bit Datenbus, Bausteine: WIRE,NAND,AND,OR,XOR,NOT,REG,SWITCH,LED,CLK,INC
   Kompilieren: gcc -O2 -Wall -o digsim_bus64 digsim_bus64.c -lX11 -lm
*/

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <math.h>

#define WIN_W 1100
#define WIN_H 760
#define PALETTE_W 220
#define GRID 16
#define MAX_ITER 128

typedef enum {
    T_WIRE, T_NAND, T_AND, T_OR, T_XOR, T_NOT, T_REG, T_SWITCH, T_LED, T_CLK, T_INC
} GateType;

const char *gate_names[] = {
    "WIRE","NAND","AND","OR","XOR","NOT","REG","SWITCH","LED","CLK","INC"
};

/* Forward declarations */
struct Gate;
struct Node;
struct Conn;

/* Node as linked list element holds 64-bit value */
typedef struct Node {
    uint64_t value;
    struct Node *next;
} Node;

/* Gate as linked list element */
typedef struct Gate {
    int id;
    int x,y;
    GateType type;
    int n_inputs;
    Node **inputs;      /* array of Node* pointers allocated per gate */
    Node *output;       /* pointer to Node (may be NULL for some types) */
    uint64_t out_val;
    uint64_t reg_state;     /* for REGISTER */
    uint64_t switch_state;  /* for SWITCH and CLK (0 or 1 in LSB) */
    struct Gate *next;
} Gate;

/* Connection as linked list element (for drawing and bookkeeping) */
typedef struct Conn {
    Gate *from_gate;
    Gate *to_gate;
    int to_pin;
    struct Conn *next;
} Conn;

/* Global lists */
static Gate *gates_head = NULL;
static Node *nodes_head = NULL;
static Conn *conns_head = NULL;

/* Counters for display */
static int gate_count = 0;
static int node_count = 0;
static int conn_count = 0;

/* Simulation control */
static bool running = false;
static bool redraw = true;

/* X11 */
Display *dpy;
int screen_num;
Window win;
GC gc;
XFontStruct *fontinfo;

/* UI state */
int selected_type = T_WIRE;
Gate *sel_from_gate = NULL;
int sel_from_pin = -1;

/* Utility */
int snap(int v){ return (v/GRID)*GRID; }

/* Node management */
Node *new_node(uint64_t val){
    Node *n = (Node*)malloc(sizeof(Node));
    if(!n) return NULL;
    n->value = val;
    n->next = nodes_head;
    nodes_head = n;
    node_count++;
    return n;
}
void set_node_val(Node *n, uint64_t v){
    if(!n) return;
    n->value = v;
}
uint64_t get_node_val(Node *n){
    if(!n) return 0;
    return n->value;
}
void free_nodes(){
    Node *cur = nodes_head;
    while(cur){
        Node *nx = cur->next;
        free(cur);
        cur = nx;
    }
    nodes_head = NULL;
    node_count = 0;
}

/* Gate management */
Gate *add_gate(GateType t, int x, int y){
    Gate *g = (Gate*)malloc(sizeof(Gate));
    if(!g) return NULL;
    g->id = ++gate_count; /* einfache inkrementelle id */
    g->x = x; g->y = y; g->type = t;
    g->next = gates_head;
    /* determine number of inputs */
    if(t == T_NOT) g->n_inputs = 1;
    else if(t == T_REG) g->n_inputs = 1;
    else if(t == T_WIRE) g->n_inputs = 1;
    else if(t == T_SWITCH) g->n_inputs = 0;
    else if(t == T_LED) g->n_inputs = 1;
    else if(t == T_CLK) g->n_inputs = 0;
    else g->n_inputs = 2; /* NAND, AND, OR, XOR, INC uses 1 input but we keep 2 for generality; INC will use input0 */
    if(t == T_INC) g->n_inputs = 1;
    /* allocate input pointer array (0 allowed) */
    if(g->n_inputs > 0){
        g->inputs = (Node**)malloc(sizeof(Node*) * g->n_inputs);
        for(int i=0;i<g->n_inputs;i++) g->inputs[i] = NULL;
    } else {
        g->inputs = NULL;
    }
    /* create output node for gates that have outputs */
    g->output = new_node(0ULL);
    g->out_val = 0ULL;
    g->reg_state = 0ULL;
    g->switch_state = 0ULL;
    gates_head = g;
    return g;
}
void free_gates(){
    Gate *cur = gates_head;
    while(cur){
        Gate *nx = cur->next;
        if(cur->inputs) free(cur->inputs);
        free(cur);
        cur = nx;
    }
    gates_head = NULL;
    gate_count = 0;
}

/* Connection management */
Conn *add_conn(Gate *from, Gate *to, int to_pin){
    if(!from || !to) return NULL;
    if(to_pin < 0 || to_pin >= to->n_inputs) return NULL;
    /* assign node pointer of from->output to to->inputs[to_pin] */
    to->inputs[to_pin] = from->output;
    Conn *c = (Conn*)malloc(sizeof(Conn));
    if(!c) return NULL;
    c->from_gate = from;
    c->to_gate = to;
    c->to_pin = to_pin;
    c->next = conns_head;
    conns_head = c;
    conn_count++;
    return c;
}
void free_conns(){
    Conn *cur = conns_head;
    while(cur){
        Conn *nx = cur->next;
        free(cur);
        cur = nx;
    }
    conns_head = NULL;
    conn_count = 0;
}

/* Evaluate gate logic 64-bit */
uint64_t eval_gate_logic(GateType t, uint64_t in[], int nin, uint64_t reg_state, uint64_t switch_state){
    switch(t){
        case T_WIRE: return (nin>0?in[0]:0ULL);
        case T_NAND: {
            uint64_t a = (nin>0?in[0]:0ULL);
            uint64_t b = (nin>1?in[1]:0ULL);
            return ~(a & b);
        }
        case T_AND: {
            uint64_t a = (nin>0?in[0]:0ULL);
            uint64_t b = (nin>1?in[1]:0ULL);
            return a & b;
        }
        case T_OR: {
            uint64_t a = (nin>0?in[0]:0ULL);
            uint64_t b = (nin>1?in[1]:0ULL);
            return a | b;
        }
        case T_XOR: {
            uint64_t a = (nin>0?in[0]:0ULL);
            uint64_t b = (nin>1?in[1]:0ULL);
            return a ^ b;
        }
        case T_NOT: {
            uint64_t a = (nin>0?in[0]:0ULL);
            return ~a;
        }
        case T_REG: {
            return reg_state;
        }
        case T_SWITCH: {
            /* switch_state expected 0 or 1 in LSB; broadcast to all bits if desired */
            return switch_state ? UINT64_MAX : 0ULL;
        }
        case T_LED: {
            /* LED does not drive others; return input for consistency */
            return (nin>0?in[0]:0ULL);
        }
        case T_CLK: {
            /* CLK outputs LSB as clock bit, other bits zero */
            return (switch_state & 1ULL);
        }
        case T_INC: {
            uint64_t a = (nin>0?in[0]:0ULL);
            return a + 1ULL;
        }
    }
    return 0ULL;
}

/* Simulation step: propagate until stable or max iterations */
void simulate_step(){
    for(int iter=0; iter<MAX_ITER; ++iter){
        bool changed = false;
        Gate *g = gates_head;
        while(g){
            uint64_t invals[4] = {0ULL,0ULL,0ULL,0ULL};
            for(int k=0;k<g->n_inputs;k++){
                Node *nid = g->inputs ? g->inputs[k] : NULL;
                invals[k] = (nid? get_node_val(nid) : 0ULL);
            }
            uint64_t new_out;
            if(g->type == T_REG){
                new_out = g->reg_state;
            } else if(g->type == T_SWITCH){
                new_out = eval_gate_logic(g->type, invals, g->n_inputs, g->reg_state, g->switch_state);
            } else if(g->type == T_CLK){
                new_out = eval_gate_logic(g->type, invals, g->n_inputs, g->reg_state, g->switch_state);
            } else {
                new_out = eval_gate_logic(g->type, invals, g->n_inputs, g->reg_state, g->switch_state);
            }
            if(new_out != g->out_val){
                g->out_val = new_out;
                if(g->output) set_node_val(g->output, new_out);
                changed = true;
            }
            g = g->next;
        }
        if(!changed) break;
    }
}

/* Clock tick for registers: sample inputs and update reg_state */
void clock_tick(){
    Gate *g = gates_head;
    while(g){
        if(g->type == T_REG){
            uint64_t in = 0ULL;
            if(g->n_inputs > 0 && g->inputs && g->inputs[0]) in = get_node_val(g->inputs[0]);
            g->reg_state = in;
            g->out_val = g->reg_state;
            if(g->output) set_node_val(g->output, g->out_val);
        }
        g = g->next;
    }
}

/* Drawing helpers */
void draw_text(int x, int y, const char *s){
    XDrawString(dpy, win, gc, x, y, s, strlen(s));
}
void draw_hex(int x, int y, uint64_t v){
    char buf[32];
    snprintf(buf, sizeof(buf), "0x%016" PRIx64, v);
    draw_text(x, y, buf);
}
void draw_gate(Gate *g){
    int w = 84, h = 44;
    int x = g->x, y = g->y;
    /* special drawing for SWITCH, LED, CLK */
    if(g->type == T_SWITCH){
        XDrawRectangle(dpy, win, gc, x, y, w, h);
        char buf[32];
        snprintf(buf, sizeof(buf), "SW #%d", g->id);
        draw_text(x+6, y+16, buf);
        /* toggle visual */
        int tx = x + (g->switch_state ? w-22 : 8);
        int ty = y + h - 18;
        XDrawRectangle(dpy, win, gc, x+6, y+h-22, w-12, 16);
        XFillArc(dpy, win, gc, tx, ty, 14, 14, 0, 23040);
        /* output pin */
        int py = y + h/2;
        XDrawLine(dpy, win, gc, x+w, py, x+w+12, py);
        draw_hex(x+w+18, py+6, g->out_val);
        return;
    } else if(g->type == T_LED){
        XDrawRectangle(dpy, win, gc, x, y, w, h);
        char buf[32];
        snprintf(buf, sizeof(buf), "LED #%d", g->id);
        draw_text(x+6, y+16, buf);
        int cx = x + w/2;
        int cy = y + h/2;
        unsigned long color;
        if(g->out_val) color = 0x00cc00; else color = 0xcc0000;
        XSetForeground(dpy, gc, color);
        XFillArc(dpy, win, gc, cx-12, cy-12, 24, 24, 0, 23040);
        XSetForeground(dpy, gc, BlackPixel(dpy, screen_num));
        draw_hex(x+6, y+h-6, g->out_val);
        return;
    } else if(g->type == T_CLK){
        XDrawRectangle(dpy, win, gc, x, y, w, h);
        char buf[32];
        snprintf(buf, sizeof(buf), "CLK #%d", g->id);
        draw_text(x+6, y+16, buf);
        /* small square showing state */
        int sx = x + w - 22, sy = y + 8;
        if(g->switch_state & 1ULL) XSetForeground(dpy, gc, 0x00cc00); else XSetForeground(dpy, gc, 0xcc0000);
        XFillRectangle(dpy, win, gc, sx, sy, 14, 14);
        XSetForeground(dpy, gc, BlackPixel(dpy, screen_num));
        int py = y + h/2;
        XDrawLine(dpy, win, gc, x+w, py, x+w+12, py);
        draw_hex(x+w+18, py+6, g->out_val);
        return;
    }
    /* default gate drawing */
    XDrawRectangle(dpy, win, gc, x, y, w, h);
    char buf[64];
    snprintf(buf, sizeof(buf), "%s #%d", gate_names[g->type], g->id);
    draw_text(x+6, y+18, buf);
    /* inputs */
    for(int i=0;i<g->n_inputs;i++){
        int py = y + 10 + i*(h/(g->n_inputs+1));
        XDrawLine(dpy, win, gc, x-14, py, x, py);
        XDrawArc(dpy, win, gc, x-16, py-5, 10,10,0,23040);
    }
    /* output */
    int py = y + h/2;
    XDrawLine(dpy, win, gc, x+w, py, x+w+12, py);
    XDrawArc(dpy, win, gc, x+w+10, py-5, 10,10,0,23040);
    draw_hex(x+w+18, py+6, g->out_val);
}

/* Draw connections */
void draw_connections(){
    Conn *c = conns_head;
    while(c){
        Gate *fg = c->from_gate;
        Gate *tg = c->to_gate;
        if(fg && tg){
            int fx = fg->x + 84 + 12;
            int fy = fg->y + 44/2;
            int tx = tg->x - 12;
            int ty = tg->y + 10 + c->to_pin*(44/(tg->n_inputs+1));
            XDrawLine(dpy, win, gc, fx, fy, tx, ty);
            XFillRectangle(dpy, win, gc, tx-3, ty-3, 6,6);
        }
        c = c->next;
    }
}

/* UI draw */
void draw_ui(){
    XSetForeground(dpy, gc, WhitePixel(dpy, screen_num));
    XFillRectangle(dpy, win, gc, 0, 0, WIN_W, WIN_H);
    XSetForeground(dpy, gc, 0xeeeeee);
    XFillRectangle(dpy, win, gc, 0, 0, PALETTE_W, WIN_H);
    XSetForeground(dpy, gc, BlackPixel(dpy, screen_num));
    draw_text(12, 22, "Palette:");
    int total_types = 11;
    for(int t=0;t<total_types;t++){
        int y = 44 + t*30;
        char buf[80];
        snprintf(buf, sizeof(buf), "%2d: %s", t+1, gate_names[t]);
        if(selected_type == t){
            XSetForeground(dpy, gc, 0x88ccff);
            XFillRectangle(dpy, win, gc, 10, y-18, PALETTE_W-20, 22);
            XSetForeground(dpy, gc, BlackPixel(dpy, screen_num));
        }
        draw_text(14, y, buf);
    }
    draw_text(12, 420, "Controls:");
    draw_text(14, 442, "Left click: place / toggle SWITCH/CLK");
    draw_text(14, 462, "Right click: connect (out -> in)");
    draw_text(14, 482, "r: run/pause  s: step  c: clock tick (REG sample)");
    draw_text(14, 502, "q/Esc: quit");
    /* draw gates */
    Gate *g = gates_head;
    while(g){
        draw_gate(g);
        g = g->next;
    }
    draw_connections();
    char st[160];
    snprintf(st, sizeof(st), "Gates: %d  Nodes: %d  Conns: %d  Running: %s", gate_count, node_count, conn_count, running?"YES":"NO");
    draw_text(PALETTE_W+12, 22, st);
}

/* Hit testing */
Gate *find_gate_at(int x, int y){
    Gate *g = gates_head;
    while(g){
        int gx = g->x, gy = g->y, w=84, h=44;
        if(x >= gx && x <= gx+w && y >= gy && y <= gy+h) return g;
        g = g->next;
    }
    return NULL;
}
int hit_input_pin(Gate *g, int x, int y){
    if(!g || g->n_inputs <= 0) return -1;
    int gx = g->x, gy = g->y, h=44;
    for(int k=0;k<g->n_inputs;k++){
        int py = gy + 10 + k*(h/(g->n_inputs+1));
        if(abs(y-py) <= 8 && x >= gx-20 && x <= gx+6) return k;
    }
    return -1;
}
int hit_output_pin(Gate *g, int x, int y){
    if(!g) return -1;
    int gx = g->x, gy = g->y, w=84, h=44;
    int py = gy + h/2;
    if(abs(y-py) <= 8 && x >= gx+w && x <= gx+w+24) return 0;
    return -1;
}

/* Event loop */
void event_loop(){
    XEvent ev;
    while(1){
        if(XPending(dpy)){
            XNextEvent(dpy, &ev);
            if(ev.type == Expose){
                redraw = true;
            } else if(ev.type == KeyPress){
                KeySym ks = XLookupKeysym(&ev.xkey, 0);
                if(ks == XK_q || ks == XK_Escape) break;
                if(ks >= XK_1 && ks <= XK_9){
                    selected_type = (int)(ks - XK_1);
                    redraw = true;
                } else if(ks == XK_0){ /* allow 10/11 via 0 and - */
                    /* map 0 -> 10 (CLK), - -> 11 (INC) optionally */
                } else if(ks == XK_r){
                    running = !running;
                } else if(ks == XK_s){
                    simulate_step();
                    redraw = true;
                } else if(ks == XK_c){
                    clock_tick();
                    simulate_step();
                    redraw = true;
                } else if(ks == XK_minus){ /* map '-' to INC (11) */
                    selected_type = 10; redraw = true;
                } else if(ks == XK_equal){ /* map '=' to CLK (10) */
                    selected_type = 9; redraw = true;
                }
            } else if(ev.type == ButtonPress){
                int mx = ev.xbutton.x, my = ev.xbutton.y;
                if(ev.xbutton.button == Button1){
                    if(mx < PALETTE_W){
                        int idx = (my - 44) / 30;
                        if(idx >=0 && idx < 11){
                            selected_type = idx;
                            redraw = true;
                        }
                    } else {
                        /* check if clicked on existing gate */
                        Gate *hit = find_gate_at(mx, my);
                        if(hit){
                            /* if it's a SWITCH or CLK, toggle it */
                            if(hit->type == T_SWITCH){
                                hit->switch_state = hit->switch_state ? 0ULL : 1ULL;
                                hit->out_val = eval_gate_logic(hit->type, NULL, 0, hit->reg_state, hit->switch_state);
                                if(hit->output) set_node_val(hit->output, hit->out_val);
                                simulate_step();
                                redraw = true;
                            } else if(hit->type == T_CLK){
                                hit->switch_state = hit->switch_state ? 0ULL : 1ULL;
                                hit->out_val = eval_gate_logic(hit->type, NULL, 0, hit->reg_state, hit->switch_state);
                                if(hit->output) set_node_val(hit->output, hit->out_val);
                                simulate_step();
                                redraw = true;
                            } else {
                                /* otherwise do nothing on left-click (could implement move) */
                            }
                        } else {
                            /* place new gate */
                            int px = snap(mx - PALETTE_W) + PALETTE_W;
                            int py = snap(my);
                            add_gate(selected_type, px, py);
                            simulate_step();
                            redraw = true;
                        }
                    }
                } else if(ev.xbutton.button == Button3){
                    if(mx >= PALETTE_W){
                        Gate *gid = find_gate_at(mx, my);
                        if(gid){
                            int op = hit_output_pin(gid, mx, my);
                            int ip = hit_input_pin(gid, mx, my);
                            if(sel_from_gate == NULL){
                                if(op >= 0){
                                    sel_from_gate = gid;
                                    sel_from_pin = op;
                                }
                            } else {
                                if(ip >= 0 && gid != sel_from_gate){
                                    add_conn(sel_from_gate, gid, ip);
                                    sel_from_gate = NULL;
                                    sel_from_pin = -1;
                                    simulate_step();
                                    redraw = true;
                                }
                            }
                        }
                    }
                }
            } else if(ev.type == ClientMessage){
                break;
            }
        } else {
            if(running){
                simulate_step();
                redraw = true;
                usleep(70000);
            } else {
                usleep(20000);
            }
        }
        if(redraw){
            draw_ui();
            XFlush(dpy);
            redraw = false;
        }
    }
}

/* X11 init */
int init_x(){
    dpy = XOpenDisplay(NULL);
    if(!dpy){ fprintf(stderr,"Cannot open display\n"); return 0; }
    screen_num = DefaultScreen(dpy);
    win = XCreateSimpleWindow(dpy, RootWindow(dpy, screen_num), 10, 10, WIN_W, WIN_H, 1,
                              BlackPixel(dpy, screen_num), WhitePixel(dpy, screen_num));
    XSelectInput(dpy, win, ExposureMask | KeyPressMask | ButtonPressMask | StructureNotifyMask);
    XMapWindow(dpy, win);
    gc = XCreateGC(dpy, win, 0, NULL);
    fontinfo = XLoadQueryFont(dpy, "fixed");
    if(fontinfo) XSetFont(dpy, gc, fontinfo->fid);
    return 1;
}

/* Demo setup */
void demo_setup(){
    /* create a small demo: CLK -> REG, SWITCH -> INC -> REG -> LED */
    Gate *clk = add_gate(T_CLK, PALETTE_W + 40, 60);
    Gate *sw = add_gate(T_SWITCH, PALETTE_W + 40, 160);
    Gate *wire = add_gate(T_WIRE, PALETTE_W + 40, 260);
    Gate *inc = add_gate(T_INC, PALETTE_W + 260, 160);
    Gate *reg = add_gate(T_REG, PALETTE_W + 460, 160);
    Gate *led = add_gate(T_LED, PALETTE_W + 660, 160);
    /* connections: SWITCH -> INC -> REG -> LED */
    add_conn(sw, inc, 0);
    add_conn(inc, reg, 0);
    add_conn(reg, led, 0);
    /* set initial states */
    sw->switch_state = 1ULL; /* broadcast to all bits => all ones */
    sw->out_val = eval_gate_logic(sw->type, NULL, 0, sw->reg_state, sw->switch_state);
    if(sw->output) set_node_val(sw->output, sw->out_val);
    simulate_step();
}

/* Cleanup */
void cleanup_all(){
    free_conns();
    free_gates();
    free_nodes();
    if(fontinfo) XFreeFont(dpy, fontinfo);
    if(gc) XFreeGC(dpy, gc);
    if(dpy) XCloseDisplay(dpy);
}

/* main */
int main(int argc, char **argv){
    if(!init_x()) return 1;
    demo_setup();
    event_loop();
    cleanup_all();
    return 0;
}

