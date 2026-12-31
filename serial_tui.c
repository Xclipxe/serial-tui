#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <locale.h>
#include <ncurses.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <vterm.h>
#include <wchar.h>

#define MAX_PORTS      16
#define SB_MAX_LINES   4000
#define PRELOAD_BYTES  32768
#define READ_BUF_SIZE  8192

/* Classic Linux menuconfig (lxdialog) color pairs */
enum {
    CP_SCREEN = 1,       /* White on Blue: desktop background */
    CP_TITLE,            /* Bold Yellow on Blue: top title */
    CP_SHADOW,           /* Black on Black: 3D drop shadow */
    CP_DIALOG,           /* Black on White: dialog box background */
    CP_BORDER_HI,        /* Bold White on White: 3D highlight border */
    CP_BORDER_LO,        /* Black on White: 3D shadow border */
    CP_TAB_INACTIVE,     /* Black on White: unselected port tab */
    CP_TAB_ACTIVE,       /* Bold White on Blue: focused pane's port tab */
    CP_TAB_SECOND,       /* Black on Cyan: secondary split pane's port tab */
    CP_BTN_KEY,          /* Bold Red on White: shortcut key highlight */
    CP_PANE_HDR_ACT,     /* Bold Yellow on Blue: focused pane header */
    CP_PANE_HDR_INACT,   /* Black on White: unfocused pane header */
    CP_STATUS_OK,        /* Bold Green on White: connected indicator */
    CP_STATUS_ERR,       /* Bold Red on White: disconnected indicator */
    CP_INPUT_BANNER,     /* Bold White on Red: interactive input mode */
    CP_TERM_BASE = 20    /* 20..27: ANSI 8 fg colors on Black bg */
};

typedef struct {
    int cols;
    VTermScreenCell *cells;
} SbLine;

typedef struct {
    char stem[128];        /* e.g. ttyUSB0 */
    char label[128];       /* e.g. usb0 */
    char pty_path[700];    /* ~/.serial/ttyUSB0.pty */
    char sock_path[700];   /* ~/.serial/ttyUSB0.sock */
    char log_path[700];    /* ~/.serial/ttyUSB0.log */
    char conn_mode[16];    /* "sock" or "pty" */

    int fd;
    bool connected;
    time_t last_retry;
    uint64_t rx_bytes;

    VTerm *vt;
    VTermScreen *screen;
    int vt_rows;
    int vt_cols;
    bool dirty;

    /* Scrollback ring buffer */
    SbLine sb[SB_MAX_LINES];
    int sb_head;   /* oldest entry index */
    int sb_count;  /* number of stored lines */

    /* UI hit-testing for top bar */
    int tab_x1;
    int tab_x2;
} Port;

typedef struct {
    int port_idx;
    int scroll_offset; /* 0 = live bottom; >0 = lines scrolled up */
    int win_x1, win_y1, win_x2, win_y2;
} Pane;

typedef struct {
    char serial_dir[512];
    bool force_pty;
    bool preload_log;

    Port ports[MAX_PORTS];
    int port_count;

    bool split_mode;
    int active_pane; /* 0 = left/single, 1 = right */
    Pane panes[2];

    bool input_mode;
    bool running;
    bool need_redraw;

    /* Clickable top-bar toggle */
    int split_btn_x1;
    int split_btn_x2;
} App;

static App g_app;

/* ---------- Helpers ---------- */

static int nat_cmp(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    while (*sa && *sb) {
        if (isdigit((unsigned char)*sa) && isdigit((unsigned char)*sb)) {
            char *ea, *eb;
            unsigned long na = strtoul(sa, &ea, 10);
            unsigned long nb = strtoul(sb, &eb, 10);
            if (na != nb) return (na < nb) ? -1 : 1;
            sa = ea;
            sb = eb;
        } else {
            if (*sa != *sb) return ((unsigned char)*sa < (unsigned char)*sb) ? -1 : 1;
            sa++;
            sb++;
        }
    }
    return ((unsigned char)*sa) - ((unsigned char)*sb);
}

static void make_short_label(const char *stem, char *out, size_t out_sz) {
    if (strncasecmp(stem, "ttyUSB", 6) == 0 && isdigit((unsigned char)stem[6])) {
        snprintf(out, out_sz, "usb%s", stem + 6);
    } else if (strncasecmp(stem, "ttyACM", 6) == 0 && isdigit((unsigned char)stem[6])) {
        snprintf(out, out_sz, "acm%s", stem + 6);
    } else {
        snprintf(out, out_sz, "%s", stem);
    }
}

/* ---------- Scrollback & VTerm callbacks ---------- */

static void sb_free_all(Port *p) {
    for (int i = 0; i < SB_MAX_LINES; i++) {
        free(p->sb[i].cells);
        p->sb[i].cells = NULL;
        p->sb[i].cols = 0;
    }
    p->sb_head = 0;
    p->sb_count = 0;
}

static int cb_sb_pushline(int cols, const VTermScreenCell *cells, void *user) {
    Port *p = (Port *)user;
    int idx;
    if (p->sb_count < SB_MAX_LINES) {
        idx = (p->sb_head + p->sb_count) % SB_MAX_LINES;
        p->sb_count++;
    } else {
        idx = p->sb_head;
        p->sb_head = (p->sb_head + 1) % SB_MAX_LINES;
        free(p->sb[idx].cells);
        p->sb[idx].cells = NULL;
    }

    p->sb[idx].cols = cols;
    if (cols > 0) {
        p->sb[idx].cells = malloc((size_t)cols * sizeof(VTermScreenCell));
        if (p->sb[idx].cells) {
            memcpy(p->sb[idx].cells, cells, (size_t)cols * sizeof(VTermScreenCell));
        } else {
            p->sb[idx].cols = 0;
        }
    }

    /* Keep scrolled-up panes anchored to the same text */
    for (int i = 0; i < 2; i++) {
        if (g_app.panes[i].port_idx >= 0 &&
            &g_app.ports[g_app.panes[i].port_idx] == p &&
            g_app.panes[i].scroll_offset > 0) {
            if (g_app.panes[i].scroll_offset < p->sb_count)
                g_app.panes[i].scroll_offset++;
        }
    }
    return 1;
}

static int cb_sb_popline(int cols, VTermScreenCell *cells, void *user) {
    Port *p = (Port *)user;
    if (p->sb_count <= 0) return 0;

    int idx = (p->sb_head + p->sb_count - 1) % SB_MAX_LINES;
    p->sb_count--;

    int copy_cols = p->sb[idx].cols < cols ? p->sb[idx].cols : cols;
    if (copy_cols > 0 && p->sb[idx].cells) {
        memcpy(cells, p->sb[idx].cells, (size_t)copy_cols * sizeof(VTermScreenCell));
    }
    for (int c = copy_cols; c < cols; c++) {
        memset(&cells[c], 0, sizeof(VTermScreenCell));
        cells[c].width = 1;
        cells[c].fg.type = VTERM_COLOR_DEFAULT_FG;
        cells[c].bg.type = VTERM_COLOR_DEFAULT_BG;
    }

    free(p->sb[idx].cells);
    p->sb[idx].cells = NULL;
    p->sb[idx].cols = 0;
    return 1;
}

static int cb_sb_clear(void *user) {
    sb_free_all((Port *)user);
    return 1;
}

static int cb_damage(VTermRect rect, void *user) {
    (void)rect;
    Port *p = (Port *)user;
    p->dirty = true;
    g_app.need_redraw = true;
    return 1;
}

static int cb_movecursor(VTermPos pos, VTermPos oldpos, int visible, void *user) {
    (void)pos; (void)oldpos; (void)visible;
    Port *p = (Port *)user;
    p->dirty = true;
    g_app.need_redraw = true;
    return 1;
}

static const VTermScreenCallbacks g_vt_callbacks = {
    .damage      = cb_damage,
    .movecursor  = cb_movecursor,
    .sb_pushline = cb_sb_pushline,
    .sb_popline  = cb_sb_popline,
    .sb_clear    = cb_sb_clear,
};

static void port_init_vterm(Port *p, int rows, int cols) {
    if (rows < 4) rows = 24;
    if (cols < 10) cols = 80;
    p->vt_rows = rows;
    p->vt_cols = cols;
    p->vt = vterm_new(rows, cols);
    vterm_set_utf8(p->vt, 1);
    p->screen = vterm_obtain_screen(p->vt);
    vterm_screen_enable_reflow(p->screen, true);
    vterm_screen_enable_altscreen(p->screen, 0);
    vterm_screen_set_callbacks(p->screen, &g_vt_callbacks, p);
    vterm_screen_reset(p->screen, 1);
}

static void port_resize_vterm(Port *p, int rows, int cols) {
    if (!p->vt) return;
    if (rows < 2) rows = 2;
    if (cols < 8) cols = 8;
    if (p->vt_rows == rows && p->vt_cols == cols) return;
    p->vt_rows = rows;
    p->vt_cols = cols;
    vterm_set_size(p->vt, rows, cols);
    p->dirty = true;
}

/* ---------- Serial Connection (sock / pty) ---------- */

static void port_disconnect(Port *p) {
    if (p->fd >= 0) {
        close(p->fd);
        p->fd = -1;
    }
    p->connected = false;
}

static bool port_connect_sock(Port *p) {
    struct stat st;
    if (stat(p->sock_path, &st) != 0 || !S_ISSOCK(st.st_mode))
        return false;

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(p->sock_path) >= sizeof(addr.sun_path)) {
        close(fd);
        return false;
    }
    strcpy(addr.sun_path, p->sock_path);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 && errno != EINPROGRESS) {
        close(fd);
        return false;
    }

    p->fd = fd;
    p->connected = true;
    snprintf(p->conn_mode, sizeof(p->conn_mode), "sock");
    return true;
}

static bool port_connect_pty(Port *p) {
    int fd = open(p->pty_path, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return false;

    struct termios tio;
    if (tcgetattr(fd, &tio) == 0) {
        cfmakeraw(&tio);
        tcsetattr(fd, TCSANOW, &tio);
    }

    p->fd = fd;
    p->connected = true;
    snprintf(p->conn_mode, sizeof(p->conn_mode), "pty");
    return true;
}

static void port_connect(Port *p) {
    port_disconnect(p);
    p->last_retry = time(NULL);

    if (!g_app.force_pty) {
        if (port_connect_sock(p)) return;
    }
    if (port_connect_pty(p)) return;

    snprintf(p->conn_mode, sizeof(p->conn_mode), "down");
}

static void port_preload_log(Port *p) {
    if (!g_app.preload_log || !p->vt) return;
    int fd = open(p->log_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        close(fd);
        return;
    }

    off_t start = (st.st_size > PRELOAD_BYTES) ? (st.st_size - PRELOAD_BYTES) : 0;
    if (start > 0) lseek(fd, start, SEEK_SET);

    char *buf = malloc(PRELOAD_BYTES + 1);
    if (!buf) {
        close(fd);
        return;
    }
    ssize_t n = read(fd, buf, PRELOAD_BYTES);
    close(fd);

    if (n > 0) {
        char *feed = buf;
        size_t len = (size_t)n;
        if (start > 0) {
            char *nl = memchr(buf, '\n', len);
            if (nl && (size_t)(nl - buf + 1) < len) {
                feed = nl + 1;
                len -= (size_t)(feed - buf);
            }
        }
        vterm_input_write(p->vt, feed, len);
    }
    free(buf);
}

static void port_free(Port *p) {
    port_disconnect(p);
    sb_free_all(p);
    if (p->vt) {
        vterm_free(p->vt);
        p->vt = NULL;
        p->screen = NULL;
    }
}

static int find_port_by_stem(const char *stem) {
    for (int i = 0; i < g_app.port_count; i++) {
        if (strcmp(g_app.ports[i].stem, stem) == 0)
            return i;
    }
    return -1;
}

static void discover_ports(bool is_rescan) {
    char pattern[600];
    snprintf(pattern, sizeof(pattern), "%s/*.pty", g_app.serial_dir);

    glob_t gl;
    memset(&gl, 0, sizeof(gl));
    int rc = glob(pattern, 0, NULL, &gl);
    if (rc != 0 || gl.gl_pathc == 0) {
        globfree(&gl);
        return;
    }

    qsort(gl.gl_pathv, gl.gl_pathc, sizeof(char *), nat_cmp);

    for (size_t i = 0; i < gl.gl_pathc && g_app.port_count < MAX_PORTS; i++) {
        const char *full = gl.gl_pathv[i];
        const char *base = strrchr(full, '/');
        base = base ? base + 1 : full;

        size_t blen = strlen(base);
        if (blen <= 4 || strcmp(base + blen - 4, ".pty") != 0)
            continue;

        char stem[128];
        size_t slen = blen - 4;
        if (slen >= sizeof(stem)) slen = sizeof(stem) - 1;
        memcpy(stem, base, slen);
        stem[slen] = '\0';

        int existing = find_port_by_stem(stem);
        if (existing >= 0) {
            if (!g_app.ports[existing].connected)
                port_connect(&g_app.ports[existing]);
            continue;
        }

        Port *p = &g_app.ports[g_app.port_count++];
        memset(p, 0, sizeof(*p));
        p->fd = -1;
        char dir_copy[512];
        snprintf(dir_copy, sizeof(dir_copy), "%s", g_app.serial_dir);
        snprintf(p->stem, sizeof(p->stem), "%s", stem);
        make_short_label(stem, p->label, sizeof(p->label));
        snprintf(p->pty_path, sizeof(p->pty_path), "%s", full);
        snprintf(p->sock_path, sizeof(p->sock_path), "%s/%s.sock", dir_copy, stem);
        snprintf(p->log_path, sizeof(p->log_path), "%s/%s.log", dir_copy, stem);

        port_init_vterm(p, 24, 80);
        port_preload_log(p);
        port_connect(p);
        (void)is_rescan;
    }

    globfree(&gl);

    /* Ensure panes point to valid ports */
    if (g_app.port_count > 0) {
        if (g_app.panes[0].port_idx < 0 || g_app.panes[0].port_idx >= g_app.port_count)
            g_app.panes[0].port_idx = 0;
        if (g_app.panes[1].port_idx < 0 || g_app.panes[1].port_idx >= g_app.port_count)
            g_app.panes[1].port_idx = (g_app.port_count > 1) ? 1 : 0;
    }
}

/* ---------- Color & Drawing Helpers (menuconfig / lxdialog look) ---------- */

static void init_colors_menuconfig(void) {
    start_color();
    init_pair(CP_SCREEN,         COLOR_WHITE,  COLOR_BLUE);
    init_pair(CP_TITLE,          COLOR_YELLOW, COLOR_BLUE);
    init_pair(CP_SHADOW,         COLOR_BLACK,  COLOR_BLACK);
    init_pair(CP_DIALOG,         COLOR_BLACK,  COLOR_WHITE);
    init_pair(CP_BORDER_HI,      COLOR_WHITE,  COLOR_WHITE);
    init_pair(CP_BORDER_LO,      COLOR_BLACK,  COLOR_WHITE);
    init_pair(CP_TAB_INACTIVE,   COLOR_BLACK,  COLOR_WHITE);
    init_pair(CP_TAB_ACTIVE,     COLOR_WHITE,  COLOR_BLUE);
    init_pair(CP_TAB_SECOND,     COLOR_BLACK,  COLOR_CYAN);
    init_pair(CP_BTN_KEY,        COLOR_RED,    COLOR_WHITE);
    init_pair(CP_PANE_HDR_ACT,   COLOR_YELLOW, COLOR_BLUE);
    init_pair(CP_PANE_HDR_INACT, COLOR_BLACK,  COLOR_WHITE);
    init_pair(CP_STATUS_OK,      COLOR_GREEN,  COLOR_WHITE);
    init_pair(CP_STATUS_ERR,     COLOR_RED,    COLOR_WHITE);
    init_pair(CP_INPUT_BANNER,   COLOR_WHITE,  COLOR_RED);

    /* ANSI 8 foreground colors on black background for serial console */
    static const short ansi8[8] = {
        COLOR_BLACK, COLOR_RED, COLOR_GREEN, COLOR_YELLOW,
        COLOR_BLUE, COLOR_MAGENTA, COLOR_CYAN, COLOR_WHITE
    };
    for (int i = 0; i < 8; i++) {
        init_pair((short)(CP_TERM_BASE + i), ansi8[i], COLOR_BLACK);
    }
}

static int rgb_to_ansi8(uint8_t r, uint8_t g, uint8_t b, bool *bright) {
    *bright = (r > 170 || g > 170 || b > 170);
    int rb = (r > 96) ? 1 : 0;
    int gb = (g > 96) ? 2 : 0;
    int bb = (b > 96) ? 4 : 0;
    return rb | gb | bb;
}

static int vterm_fg_to_ansi8(VTermScreen *screen, VTermColor col, bool *bright) {
    *bright = false;
    if (VTERM_COLOR_IS_DEFAULT_FG(&col))
        return 7; /* white */
    if (VTERM_COLOR_IS_INDEXED(&col)) {
        if (col.indexed.idx < 8)
            return col.indexed.idx;
        if (col.indexed.idx < 16) {
            *bright = true;
            return col.indexed.idx - 8;
        }
        vterm_screen_convert_color_to_rgb(screen, &col);
    }
    if (VTERM_COLOR_IS_RGB(&col)) {
        return rgb_to_ansi8(col.rgb.red, col.rgb.green, col.rgb.blue, bright);
    }
    return 7;
}

static void draw_bevel_box(int y, int x, int h, int w, bool shadow) {
    if (h < 3 || w < 4) return;

    /* Fill dialog interior */
    attrset(COLOR_PAIR(CP_DIALOG));
    for (int r = y + 1; r < y + h - 1; r++) {
        move(r, x + 1);
        for (int c = x + 1; c < x + w - 1; c++)
            addch(' ');
    }

    /* Top and left bright highlight (lxdialog 3D bevel) */
    attrset(COLOR_PAIR(CP_BORDER_HI) | A_BOLD);
    mvaddch(y, x, ACS_ULCORNER);
    for (int c = x + 1; c < x + w - 1; c++) addch(ACS_HLINE);
    for (int r = y + 1; r < y + h - 1; r++) mvaddch(r, x, ACS_VLINE);
    mvaddch(y + h - 1, x, ACS_LLCORNER);

    /* Right and bottom dark border */
    attrset(COLOR_PAIR(CP_BORDER_LO));
    mvaddch(y, x + w - 1, ACS_URCORNER);
    for (int r = y + 1; r < y + h - 1; r++) mvaddch(r, x + w - 1, ACS_VLINE);
    for (int c = x + 1; c < x + w - 1; c++) mvaddch(y + h - 1, c, ACS_HLINE);
    mvaddch(y + h - 1, x + w - 1, ACS_LRCORNER);

    /* Classic menuconfig drop shadow */
    if (shadow) {
        attrset(COLOR_PAIR(CP_SHADOW));
        for (int r = y + 1; r <= y + h && r < LINES; r++) {
            if (x + w < COLS)     mvaddch(r, x + w, ' ');
            if (x + w + 1 < COLS) mvaddch(r, x + w + 1, ' ');
        }
        if (y + h < LINES) {
            for (int c = x + 2; c < x + w + 2 && c < COLS; c++)
                mvaddch(y + h, c, ' ');
        }
    }
}

static void render_cell(VTermScreen *screen, const VTermScreenCell *cell, int y, int x, int max_x) {
    if (x >= max_x) return;
    bool bright = false;
    int fg = vterm_fg_to_ansi8(screen, cell->fg, &bright);
    if (fg == 0 && !cell->attrs.reverse) fg = 7; /* avoid invisible black-on-black */

    attr_t attr = COLOR_PAIR(CP_TERM_BASE + fg);
    if (cell->attrs.bold || bright) attr |= A_BOLD;
    if (cell->attrs.underline)      attr |= A_UNDERLINE;
    if (cell->attrs.reverse)        attr |= A_REVERSE;

    attrset(attr);
    if (cell->chars[0] == 0) {
        mvaddch(y, x, ' ');
    } else if (cell->chars[0] < 128 && cell->chars[1] == 0) {
        char ch = (char)cell->chars[0];
        mvaddch(y, x, isprint((unsigned char)ch) ? ch : ' ');
    } else {
        wchar_t wcs[VTERM_MAX_CHARS_PER_CELL + 1];
        int k = 0;
        for (; k < VTERM_MAX_CHARS_PER_CELL && cell->chars[k]; k++)
            wcs[k] = (wchar_t)cell->chars[k];
        wcs[k] = L'\0';
        cchar_t cc;
        if (setcchar(&cc, wcs, attr, (short)(CP_TERM_BASE + fg), NULL) == OK) {
            mvadd_wch(y, x, &cc);
        } else {
            mvaddch(y, x, '?');
        }
    }
}

static void draw_pane(int pane_idx, int y, int x, int h, int w) {
    Pane *pane = &g_app.panes[pane_idx];
    pane->win_x1 = x;
    pane->win_y1 = y;
    pane->win_x2 = x + w - 1;
    pane->win_y2 = y + h - 1;

    if (h < 3 || w < 10) return;

    bool is_focused = (!g_app.split_mode || g_app.active_pane == pane_idx);

    /* Pane header bar (row y) */
    attrset(is_focused ? (COLOR_PAIR(CP_PANE_HDR_ACT) | A_BOLD)
                       : COLOR_PAIR(CP_PANE_HDR_INACT));
    move(y, x);
    for (int c = 0; c < w; c++) addch(' ');

    if (pane->port_idx < 0 || pane->port_idx >= g_app.port_count) {
        mvprintw(y, x + 1, "No ~/.serial/*.pty found");
        attrset(COLOR_PAIR(CP_TERM_BASE + 7));
        for (int r = y + 1; r < y + h; r++) {
            move(r, x);
            for (int c = 0; c < w; c++) addch(' ');
        }
        return;
    }

    Port *p = &g_app.ports[pane->port_idx];
    int term_h = h - 1;
    int term_w = w;

    /* Resize vterm to match pane dimensions (prefer focused pane if same port shown twice) */
    bool same_port_split = g_app.split_mode &&
                           g_app.panes[0].port_idx == g_app.panes[1].port_idx;
    if (!same_port_split || is_focused) {
        port_resize_vterm(p, term_h, term_w);
    }

    char hdr[256];
    const char *side = g_app.split_mode ? (pane_idx == 0 ? "L:" : "R:") : "";
    const char *mark = (g_app.split_mode && is_focused) ? " *" : "";
    if (pane->scroll_offset > 0) {
        snprintf(hdr, sizeof(hdr), " %s%s (%s) [%s] [SCROLL -%d]%s",
                 side, p->label, p->stem, p->conn_mode, pane->scroll_offset, mark);
    } else {
        snprintf(hdr, sizeof(hdr), " %s%s (%s) [%s]%s",
                 side, p->label, p->stem, p->conn_mode, mark);
    }
    mvaddnstr(y, x, hdr, w);

    /* Clamp scroll offset */
    if (pane->scroll_offset > p->sb_count)
        pane->scroll_offset = p->sb_count;
    if (pane->scroll_offset < 0)
        pane->scroll_offset = 0;

    /* Render terminal lines (scrollback + live vterm screen) */
    int sb_count = p->sb_count;
    int total_rows = sb_count + p->vt_rows;
    int view_start = total_rows - term_h - pane->scroll_offset;
    if (view_start < 0) view_start = 0;

    VTermPos cursor_pos = {0, 0};
    vterm_state_get_cursorpos(vterm_obtain_state(p->vt), &cursor_pos);

    for (int r = 0; r < term_h; r++) {
        int line_idx = view_start + r;
        int screen_y = y + 1 + r;

        /* Clear line with black terminal background */
        attrset(COLOR_PAIR(CP_TERM_BASE + 7));
        move(screen_y, x);
        for (int c = 0; c < term_w; c++) addch(' ');

        if (line_idx < sb_count) {
            int ring_idx = (p->sb_head + line_idx) % SB_MAX_LINES;
            SbLine *sbl = &p->sb[ring_idx];
            int cols = sbl->cols < term_w ? sbl->cols : term_w;
            for (int c = 0; c < cols; c++) {
                if (sbl->cells[c].width == 0) continue;
                render_cell(p->screen, &sbl->cells[c], screen_y, x + c, x + term_w);
            }
        } else {
            int vt_r = line_idx - sb_count;
            if (vt_r >= 0 && vt_r < p->vt_rows) {
                int cols = p->vt_cols < term_w ? p->vt_cols : term_w;
                for (int c = 0; c < cols; c++) {
                    VTermScreenCell cell;
                    VTermPos pos = { vt_r, c };
                    vterm_screen_get_cell(p->screen, pos, &cell);
                    if (cell.width == 0) continue;
                    /* Highlight live cursor when in input mode on focused pane */
                    if (g_app.input_mode && is_focused && pane->scroll_offset == 0 &&
                        vt_r == cursor_pos.row && c == cursor_pos.col) {
                        cell.attrs.reverse = !cell.attrs.reverse;
                    }
                    render_cell(p->screen, &cell, screen_y, x + c, x + term_w);
                }
            }
        }
    }
    p->dirty = false;
}

static void draw_menuconfig_button(int y, int *x, int max_x, const char *key, const char *label) {
    int need = (int)strlen(key) + (int)strlen(label) + 6;
    if (*x + need >= max_x) return;

    attrset(COLOR_PAIR(CP_DIALOG));
    mvaddstr(y, *x, "< ");
    *x += 2;
    attrset(COLOR_PAIR(CP_BTN_KEY) | A_BOLD);
    mvaddstr(y, *x, key);
    *x += (int)strlen(key);
    attrset(COLOR_PAIR(CP_DIALOG));
    mvaddch(y, (*x)++, ' ');
    mvaddstr(y, *x, label);
    *x += (int)strlen(label);
    mvaddstr(y, *x, " >  ");
    *x += 4;
}

static void draw_ui(void) {
    int H = LINES;
    int W = COLS;
    if (H < 10 || W < 40) {
        erase();
        mvprintw(0, 0, "Terminal too small (%dx%d), resize >= 40x10", W, H);
        refresh();
        return;
    }

    /* 1. Classic blue menuconfig desktop background */
    attrset(COLOR_PAIR(CP_SCREEN));
    for (int r = 0; r < H; r++) {
        move(r, 0);
        for (int c = 0; c < W; c++) addch(' ');
    }

    /* 2. Top title & rule (just like Linux menuconfig) */
    attrset(COLOR_PAIR(CP_TITLE) | A_BOLD);
    mvprintw(0, 2, "Serial Console Viewer (menuconfig style) - %s/*.pty", g_app.serial_dir);

    attrset(COLOR_PAIR(CP_SCREEN));
    move(1, 1);
    for (int c = 1; c < W - 1; c++) addch(ACS_HLINE);

    /* 3. Top Port Selection Bar (Row 2) */
    attrset(COLOR_PAIR(CP_DIALOG));
    move(2, 2);
    for (int c = 2; c < W - 3; c++) addch(' ');

    int cx = 3;
    attrset(COLOR_PAIR(CP_DIALOG) | A_BOLD);
    mvaddstr(2, cx, "PTY: ");
    cx += 5;

    int focused_port = g_app.panes[g_app.active_pane].port_idx;
    int other_port   = g_app.split_mode ? g_app.panes[1 - g_app.active_pane].port_idx : -1;

    for (int i = 0; i < g_app.port_count; i++) {
        Port *p = &g_app.ports[i];
        char tag[96];
        const char *lr = "";
        if (g_app.split_mode) {
            if (g_app.panes[0].port_idx == i && g_app.panes[1].port_idx == i) lr = "L+R:";
            else if (g_app.panes[0].port_idx == i) lr = "L:";
            else if (g_app.panes[1].port_idx == i) lr = "R:";
        }
        snprintf(tag, sizeof(tag), " %d:%s%s ", i + 1, lr, p->label);
        int tlen = (int)strlen(tag) + 2; /* + status dot + brackets */
        if (cx + tlen >= W - 26) {
            p->tab_x1 = p->tab_x2 = -1;
            continue;
        }

        p->tab_x1 = cx;
        bool is_focus = (i == focused_port);
        bool is_other = (g_app.split_mode && i == other_port && !is_focus);

        attr_t tab_attr = is_focus ? (COLOR_PAIR(CP_TAB_ACTIVE) | A_BOLD)
                        : is_other ? (COLOR_PAIR(CP_TAB_SECOND) | A_BOLD)
                                   : COLOR_PAIR(CP_TAB_INACTIVE);

        attrset(tab_attr);
        mvaddch(2, cx++, '[');

        /* Status dot */
        if (is_focus || is_other) {
            attrset(tab_attr);
            mvaddch(2, cx++, p->connected ? '*' : 'x');
        } else {
            attrset((p->connected ? COLOR_PAIR(CP_STATUS_OK) : COLOR_PAIR(CP_STATUS_ERR)) | A_BOLD);
            mvaddch(2, cx++, p->connected ? '*' : 'x');
        }

        attrset(tab_attr);
        mvaddstr(2, cx, tag);
        cx += (int)strlen(tag);
        mvaddch(2, cx++, ']');
        p->tab_x2 = cx - 1;

        attrset(COLOR_PAIR(CP_DIALOG));
        mvaddch(2, cx++, ' ');
    }

    /* Right side of top bar: Split toggle badge + Mode badge */
    const char *split_lbl = g_app.split_mode ? "[v:V-SPLIT ON]" : "[v:SINGLE]";
    const char *mode_lbl  = g_app.input_mode ? " INPUT (Ctrl-]) " : " NAV ";
    int right_w = (int)strlen(split_lbl) + (int)strlen(mode_lbl) + 3;
    int rx = W - 4 - right_w;
    if (rx > cx) {
        g_app.split_btn_x1 = rx;
        g_app.split_btn_x2 = rx + (int)strlen(split_lbl) - 1;
        attrset(g_app.split_mode ? (COLOR_PAIR(CP_TAB_ACTIVE) | A_BOLD)
                                 : COLOR_PAIR(CP_TAB_INACTIVE));
        mvaddstr(2, rx, split_lbl);
        rx += (int)strlen(split_lbl) + 1;

        attrset(g_app.input_mode ? (COLOR_PAIR(CP_INPUT_BANNER) | A_BOLD)
                                 : (COLOR_PAIR(CP_DIALOG) | A_BOLD));
        mvaddstr(2, rx, mode_lbl);
    } else {
        g_app.split_btn_x1 = g_app.split_btn_x2 = -1;
    }

    /* 4. Main 3D menuconfig dialog box */
    int dlg_y = 4;
    int dlg_x = 2;
    int dlg_h = H - 5; /* leaves 1 row at bottom for drop shadow */
    int dlg_w = W - 5; /* leaves 2 cols on right for drop shadow */
    draw_bevel_box(dlg_y, dlg_x, dlg_h, dlg_w, true);

    /* Inner separator above button bar */
    int sep_y = dlg_y + dlg_h - 3;
    attrset(COLOR_PAIR(CP_BORDER_HI) | A_BOLD);
    mvaddch(sep_y, dlg_x, ACS_LTEE);
    attrset(COLOR_PAIR(CP_BORDER_LO));
    for (int c = dlg_x + 1; c < dlg_x + dlg_w - 1; c++)
        mvaddch(sep_y, c, ACS_HLINE);
    mvaddch(sep_y, dlg_x + dlg_w - 1, ACS_RTEE);

    /* 5. Console pane(s) inside dialog box */
    int inner_y = dlg_y + 1;
    int inner_x = dlg_x + 1;
    int inner_h = sep_y - inner_y;
    int inner_w = dlg_w - 2;

    if (!g_app.split_mode) {
        draw_pane(0, inner_y, inner_x, inner_h, inner_w);
    } else {
        int left_w  = (inner_w - 1) / 2;
        int right_w = inner_w - 1 - left_w;
        int div_x   = inner_x + left_w;

        draw_pane(0, inner_y, inner_x, inner_h, left_w);

        /* Beveled vertical divider */
        attrset(COLOR_PAIR(CP_BORDER_LO));
        for (int r = inner_y; r < inner_y + inner_h; r++)
            mvaddch(r, div_x, ACS_VLINE);
        mvaddch(sep_y, div_x, ACS_BTEE);

        draw_pane(1, inner_y, div_x + 1, inner_h, right_w);
    }

    /* 6. Bottom menuconfig button bar */
    int btn_y = dlg_y + dlg_h - 2;
    int bx = dlg_x + 2;
    int max_bx = dlg_x + dlg_w - 2;
    if (g_app.input_mode) {
        attrset(COLOR_PAIR(CP_INPUT_BANNER) | A_BOLD);
        const char *active_lbl = (focused_port >= 0 && focused_port < g_app.port_count)
                                 ? g_app.ports[focused_port].label : "none";
        mvprintw(btn_y, bx, " INPUT MODE -> %s | Typing sends bytes to serial | Press Ctrl-] or F10 to exit ", active_lbl);
    } else {
        draw_menuconfig_button(btn_y, &bx, max_bx, "1-9", "Port");
        draw_menuconfig_button(btn_y, &bx, max_bx, "v", "V-Split");
        if (g_app.split_mode)
            draw_menuconfig_button(btn_y, &bx, max_bx, "Tab", "Focus L/R");
        draw_menuconfig_button(btn_y, &bx, max_bx, "i", "Input");
        draw_menuconfig_button(btn_y, &bx, max_bx, "PgUp/Dn", "Scroll");
        draw_menuconfig_button(btn_y, &bx, max_bx, "c", "Clear");
        draw_menuconfig_button(btn_y, &bx, max_bx, "r", "Rescan");
        draw_menuconfig_button(btn_y, &bx, max_bx, "q", "Quit");
    }

    refresh();
    g_app.need_redraw = false;
}

/* ---------- Input Handling ---------- */

static void set_input_mode(bool enable) {
    g_app.input_mode = enable;
    if (enable) {
        raw();
    } else {
        cbreak();
    }
    g_app.need_redraw = true;
}

static void toggle_split(void) {
    g_app.split_mode = !g_app.split_mode;
    if (g_app.split_mode && g_app.port_count > 1) {
        /* Pick a different port for the right pane if they are currently identical */
        if (g_app.panes[1].port_idx == g_app.panes[0].port_idx) {
            g_app.panes[1].port_idx = (g_app.panes[0].port_idx + 1) % g_app.port_count;
            g_app.panes[1].scroll_offset = 0;
        }
    }
    if (!g_app.split_mode) {
        g_app.active_pane = 0;
    }
    g_app.need_redraw = true;
}

static void select_port_for_active_pane(int idx) {
    if (idx < 0 || idx >= g_app.port_count) return;
    Pane *pane = &g_app.panes[g_app.active_pane];
    if (pane->port_idx != idx) {
        pane->port_idx = idx;
        pane->scroll_offset = 0;
        g_app.need_redraw = true;
    }
}

static void send_key_to_serial(int ch) {
    Pane *pane = &g_app.panes[g_app.active_pane];
    if (pane->port_idx < 0 || pane->port_idx >= g_app.port_count) return;
    Port *p = &g_app.ports[pane->port_idx];
    if (!p->connected || p->fd < 0) return;

    const char *seq = NULL;
    char single = 0;
    switch (ch) {
        case KEY_ENTER:
        case '\n':
        case '\r':      single = '\r'; break;
        case KEY_BACKSPACE:
        case 127:       single = 0x7f; break;
        case KEY_UP:    seq = "\x1b[A"; break;
        case KEY_DOWN:  seq = "\x1b[B"; break;
        case KEY_RIGHT: seq = "\x1b[C"; break;
        case KEY_LEFT:  seq = "\x1b[D"; break;
        case KEY_HOME:  seq = "\x1b[H"; break;
        case KEY_END:   seq = "\x1b[F"; break;
        case KEY_DC:    seq = "\x1b[3~"; break;
        default:
            if (ch >= 0 && ch <= 255) {
                single = (char)ch;
            }
            break;
    }

    if (seq) {
        ssize_t r = write(p->fd, seq, strlen(seq));
        (void)r;
    } else if (single != 0) {
        ssize_t r = write(p->fd, &single, 1);
        (void)r;
    }
    pane->scroll_offset = 0;
}

static void handle_mouse(void) {
    MEVENT ev;
    if (getmouse(&ev) != OK) return;

    /* Top bar port tab click */
    if (ev.y == 2 && (ev.bstate & (BUTTON1_CLICKED | BUTTON1_PRESSED))) {
        for (int i = 0; i < g_app.port_count; i++) {
            if (g_app.ports[i].tab_x1 >= 0 &&
                ev.x >= g_app.ports[i].tab_x1 &&
                ev.x <= g_app.ports[i].tab_x2) {
                select_port_for_active_pane(i);
                return;
            }
        }
        if (g_app.split_btn_x1 >= 0 &&
            ev.x >= g_app.split_btn_x1 && ev.x <= g_app.split_btn_x2) {
            toggle_split();
            return;
        }
    }

    /* Click inside Left or Right pane to focus it */
    if (g_app.split_mode && (ev.bstate & (BUTTON1_CLICKED | BUTTON1_PRESSED))) {
        for (int i = 0; i < 2; i++) {
            Pane *pn = &g_app.panes[i];
            if (ev.x >= pn->win_x1 && ev.x <= pn->win_x2 &&
                ev.y >= pn->win_y1 && ev.y <= pn->win_y2) {
                g_app.active_pane = i;
                g_app.need_redraw = true;
                return;
            }
        }
    }

    /* Mouse wheel scrolling */
#ifdef BUTTON4_PRESSED
    if (ev.bstate & BUTTON4_PRESSED) {
        g_app.panes[g_app.active_pane].scroll_offset += 3;
        g_app.need_redraw = true;
    }
#endif
#ifdef BUTTON5_PRESSED
    if (ev.bstate & BUTTON5_PRESSED) {
        Pane *pn = &g_app.panes[g_app.active_pane];
        pn->scroll_offset = (pn->scroll_offset > 3) ? pn->scroll_offset - 3 : 0;
        g_app.need_redraw = true;
    }
#endif
}

static void handle_key(int ch) {
    if (ch == ERR) return;
    if (ch == KEY_RESIZE) {
        g_app.need_redraw = true;
        return;
    }
    if (ch == KEY_MOUSE) {
        handle_mouse();
        return;
    }

    if (g_app.input_mode) {
        if (ch == 0x1d /* Ctrl-] */ || ch == KEY_F(10)) {
            set_input_mode(false);
        } else {
            send_key_to_serial(ch);
        }
        return;
    }

    Pane *pane = &g_app.panes[g_app.active_pane];
    int page_step = (LINES > 12) ? (LINES - 10) : 10;

    switch (ch) {
        case 'q':
        case 'Q':
        case 27: /* Esc */
            g_app.running = false;
            break;

        case 'v':
        case 'V':
        case 's':
        case 'S':
        case KEY_F(2):
            toggle_split();
            break;

        case '\t':
            if (g_app.split_mode) {
                g_app.active_pane = 1 - g_app.active_pane;
                g_app.need_redraw = true;
            }
            break;

        case KEY_LEFT:
            if (g_app.port_count > 0) {
                int idx = (pane->port_idx - 1 + g_app.port_count) % g_app.port_count;
                select_port_for_active_pane(idx);
            }
            break;

        case KEY_RIGHT:
            if (g_app.port_count > 0) {
                int idx = (pane->port_idx + 1) % g_app.port_count;
                select_port_for_active_pane(idx);
            }
            break;

        case 'i':
        case 'I':
        case '\n':
        case '\r':
        case KEY_ENTER:
            set_input_mode(true);
            break;

        case KEY_PPAGE:
            pane->scroll_offset += page_step;
            g_app.need_redraw = true;
            break;

        case KEY_NPAGE:
            pane->scroll_offset -= page_step;
            if (pane->scroll_offset < 0) pane->scroll_offset = 0;
            g_app.need_redraw = true;
            break;

        case KEY_UP:
            pane->scroll_offset += 1;
            g_app.need_redraw = true;
            break;

        case KEY_DOWN:
            if (pane->scroll_offset > 0) pane->scroll_offset -= 1;
            g_app.need_redraw = true;
            break;

        case KEY_HOME:
            if (pane->port_idx >= 0 && pane->port_idx < g_app.port_count) {
                pane->scroll_offset = g_app.ports[pane->port_idx].sb_count;
                g_app.need_redraw = true;
            }
            break;

        case KEY_END:
            pane->scroll_offset = 0;
            g_app.need_redraw = true;
            break;

        case 'c':
        case 'C':
            if (pane->port_idx >= 0 && pane->port_idx < g_app.port_count) {
                Port *p = &g_app.ports[pane->port_idx];
                sb_free_all(p);
                vterm_screen_reset(p->screen, 1);
                pane->scroll_offset = 0;
                g_app.need_redraw = true;
            }
            break;

        case 'r':
        case 'R':
            discover_ports(true);
            g_app.need_redraw = true;
            break;

        default:
            if (ch >= '1' && ch <= '9') {
                int idx = ch - '1';
                if (idx < g_app.port_count)
                    select_port_for_active_pane(idx);
            }
            break;
    }
}

/* ---------- Main ---------- */

static void print_usage(const char *prog) {
    fprintf(stderr,
        "Usage: %s [options]\n"
        "  -d DIR       Directory containing *.pty files (default: ~/.serial)\n"
        "  --pty        Open *.pty directly instead of sibling *.sock\n"
        "  --no-log     Do not preload recent output from *.log\n"
        "  --split      Start in vertical split mode\n"
        "  -h, --help   Show this help\n",
        prog);
}

int main(int argc, char **argv) {
    setlocale(LC_ALL, "");
    memset(&g_app, 0, sizeof(g_app));
    g_app.preload_log = true;
    g_app.running = true;
    g_app.need_redraw = true;
    g_app.panes[0].port_idx = -1;
    g_app.panes[1].port_idx = -1;

    const char *home = getenv("HOME");
    if (!home) home = ".";
    snprintf(g_app.serial_dir, sizeof(g_app.serial_dir), "%s/.serial", home);

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
            snprintf(g_app.serial_dir, sizeof(g_app.serial_dir), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--pty") == 0) {
            g_app.force_pty = true;
        } else if (strcmp(argv[i], "--no-log") == 0) {
            g_app.preload_log = false;
        } else if (strcmp(argv[i], "--split") == 0) {
            g_app.split_mode = true;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    signal(SIGPIPE, SIG_IGN);
    discover_ports(false);

    /* Initialize ncurses */
    initscr();
    cbreak();
    noecho();
    keypad(stdscr, TRUE);
    nodelay(stdscr, TRUE);
    curs_set(0);
    set_escdelay(25);
    mousemask(BUTTON1_CLICKED | BUTTON1_PRESSED | BUTTON4_PRESSED | BUTTON5_PRESSED, NULL);
    init_colors_menuconfig();

    char rbuf[READ_BUF_SIZE];

    while (g_app.running) {
        if (g_app.need_redraw) {
            draw_ui();
        }

        struct pollfd pfds[MAX_PORTS + 1];
        int port_map[MAX_PORTS + 1];
        int nfds = 0;

        pfds[nfds].fd = STDIN_FILENO;
        pfds[nfds].events = POLLIN;
        port_map[nfds] = -1;
        nfds++;

        for (int i = 0; i < g_app.port_count; i++) {
            if (g_app.ports[i].connected && g_app.ports[i].fd >= 0) {
                pfds[nfds].fd = g_app.ports[i].fd;
                pfds[nfds].events = POLLIN;
                port_map[nfds] = i;
                nfds++;
            }
        }

        int prc = poll(pfds, (nfds_t)nfds, 100);
        if (prc < 0) {
            if (errno == EINTR) {
                g_app.need_redraw = true;
                continue;
            }
            break;
        }

        /* Drain stdin keys */
        if (pfds[0].revents & POLLIN) {
            int ch;
            while ((ch = getch()) != ERR) {
                handle_key(ch);
                if (!g_app.running) break;
            }
        }

        /* Drain serial ports */
        for (int k = 1; k < nfds; k++) {
            if (!(pfds[k].revents & (POLLIN | POLLHUP | POLLERR)))
                continue;
            Port *p = &g_app.ports[port_map[k]];
            ssize_t n = read(p->fd, rbuf, sizeof(rbuf));
            if (n > 0) {
                p->rx_bytes += (uint64_t)n;
                vterm_input_write(p->vt, rbuf, (size_t)n);
                g_app.need_redraw = true;
            } else if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                port_disconnect(p);
                g_app.need_redraw = true;
            }
        }

        /* Periodic auto-reconnect for disconnected ports */
        time_t now = time(NULL);
        for (int i = 0; i < g_app.port_count; i++) {
            Port *p = &g_app.ports[i];
            if (!p->connected && (now - p->last_retry) >= 2) {
                port_connect(p);
                if (p->connected)
                    g_app.need_redraw = true;
            }
        }
    }

    endwin();
    for (int i = 0; i < g_app.port_count; i++) {
        port_free(&g_app.ports[i]);
    }
    return 0;
}
