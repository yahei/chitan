#include <stdbool.h>
#include <time.h>

#include "font.h"
#include "term.h"

typedef long long int   nsec;
#define GIGA            (1000000000)
#define tstons(t)       ((long long)(t).tv_sec * GIGA + (t).tv_nsec)
#define nstots(t)       (struct timespec){ (t) / GIGA, (t) % GIGA }

enum timer_names { BLINK_TIMER, RAPID_TIMER, CARET_TIMER, TIMER_NUM };

typedef struct DispInfo {
	Display *disp;
	int screen;
	Window root;
	Visual *visual;
	Colormap cmap;
} DispInfo;

typedef struct Drawing {
	DispInfo *dinfo;
	XFont *xfont;
	Pixmap pixmap, pixbuf;
	unsigned int depth;
	GC gc;
	XftDraw *draw;
	int width, height, xpad, ypad;
	int rows, cols;
	bool focus, clear_flag;
	nsec time_b;
	nsec caret_time, bell_time;
	bool timer_active[TIMER_NUM];
	Line **new_lines, **old_lines;
	Color palette[PALETTE_SIZE];
	int cx, cy, ctype, DECTCEM;
	int scr, prevfst;
	int clear_x, clear_y, clear_w, clear_h;
	int bell_cnt, palette_cnt;
} Drawing;

typedef struct Pane {
	Term *term;
	Selection sel;
	struct ScrBuf *prevbuf;
	Drawing d;
} Pane;

Pane *createPane(DispInfo *, XFont *, int, int, int, int, Term *);
void destroyPane(Pane *);
void setPaneSize(Drawing *, int, int);
void mouseEvent(Pane *, XEvent *);
void scrollPane(Drawing *, int);
void selectPane(Pane *, int, int, bool, bool, enum select_unit);
nsec getNextTime(Drawing *, nsec);
void snapshot(Pane *, nsec);
int drawPane(Drawing *, nsec, Line *, int);
