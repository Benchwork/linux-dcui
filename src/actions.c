#define _GNU_SOURCE

#include "actions.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <netinet/in.h>
#include <pwd.h>
#include <security/pam_appl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#ifndef TIOCLINUX
#define TIOCLINUX 0x541C
#endif
#ifndef TIOCL_UNBLANKSCREEN
#define TIOCL_UNBLANKSCREEN 4
#endif
#ifndef TIOCL_SETVESABLANK
#define TIOCL_SETVESABLANK 10
#endif
#ifndef TIOCL_BLANKSCREEN
#define TIOCL_BLANKSCREEN 14
#endif

/* Five minutes of no keys, then one minute in black and white, then off. */
#define UI_MONO_AFTER  (5 * 60)
#define UI_BLANK_AFTER (6 * 60)

enum {
    UI_AWAKE = 0,
    UI_MONO,
    UI_BLANK
};

int ui_has_color = 0;

enum {
    ACT_BACK = -1,
    ACT_CLOSE = -2,
    ACT_STOP = -3,
    ACT_EXIT = -4
};

enum {
    BE_NONE = 0,
    BE_NM,
    BE_NETWORKD,
    BE_IFUPDOWN
};

enum {
    FF_IFACE = 0,
    FF_MODE,
    FF_IP,
    FF_MASK,
    FF_GW,
    FF_DNS,
    FF_COUNT
};

enum { LOG_MAX = 100, LOG_W = 200 };

typedef struct {
    int iface_idx;
    int dhcp;
    char ip[DCUI_ADDR_LEN];
    char mask[DCUI_ADDR_LEN];
    char gw[DCUI_ADDR_LEN];
    char dns[DCUI_ADDR_LEN];
    int field;
    int cur;
    char error[180];
} net_form_t;

void ui_init_colors(void)
{
    if (!has_colors()) {
        ui_has_color = 0;
        return;
    }
    start_color();
    init_pair(CP_TEXT, COLOR_WHITE, COLOR_BLACK);
    init_pair(CP_HEADER, COLOR_YELLOW, COLOR_BLACK);
    init_pair(CP_BAR, COLOR_BLACK, COLOR_YELLOW);
    init_pair(CP_SELECT, COLOR_BLACK, COLOR_WHITE);
    ui_has_color = 1;
}

static time_t ui_last_input;
static int ui_shown = UI_AWAKE;

void ui_note_activity(void)
{
    ui_last_input = time(NULL);
}

static int ui_idle_phase(void)
{
    time_t now = time(NULL);
    time_t idle = now - ui_last_input;

    if (idle < 0) {
        ui_last_input = now;
        return UI_AWAKE;
    }
    if (idle >= UI_BLANK_AFTER)
        return UI_BLANK;
    if (idle >= UI_MONO_AFTER)
        return UI_MONO;
    return UI_AWAKE;
}

static void ui_set_mono(int on)
{
    if (!ui_has_color)
        return;
    if (on) {
        init_pair(CP_HEADER, COLOR_WHITE, COLOR_BLACK);
        init_pair(CP_BAR, COLOR_BLACK, COLOR_WHITE);
    } else {
        init_pair(CP_HEADER, COLOR_YELLOW, COLOR_BLACK);
        init_pair(CP_BAR, COLOR_BLACK, COLOR_YELLOW);
    }
}

static void console_vesa(int tty, int mode)
{
    char arg[2];

    arg[0] = TIOCL_SETVESABLANK;
    arg[1] = (char)mode;
    if (tty >= 0)
        ioctl(tty, TIOCLINUX, arg);
}

static void console_blank(int tty, int on)
{
    char sub = on ? TIOCL_BLANKSCREEN : TIOCL_UNBLANKSCREEN;

    if (tty >= 0 && ioctl(tty, TIOCLINUX, &sub) == 0)
        return;
    if (!on)
        return;
    attrset(ui_has_color ? (int)COLOR_PAIR(CP_TEXT) : A_NORMAL);
    clear();
    refresh();
}

/* Block until any key. The key is not returned to the caller. */
static void ui_run_blank(void)
{
    int tty = open("/dev/tty", O_RDWR | O_CLOEXEC);

    ui_shown = UI_BLANK;
    if (tty >= 0)
        console_vesa(tty, 3);
    console_blank(tty, 1);
    untouchwin(stdscr);
    while (!ui_stop) {
        int ch = getch();

        if (ch == ERR)
            continue;
        if (ch == 27) {
            timeout(0);
            while (getch() != ERR)
                ;
            timeout(1000);
        }
        break;
    }
    console_blank(tty, 0);
    if (tty >= 0) {
        console_vesa(tty, 0);
        close(tty);
    }
    ui_set_mono(0);
    ui_shown = UI_AWAKE;
    ui_note_activity();
}

int ui_catch_idle(void)
{
    int phase = ui_idle_phase();

    if (phase == UI_BLANK) {
        ui_run_blank();
        return 1;
    }
    if (phase != ui_shown) {
        ui_set_mono(phase == UI_MONO);
        ui_shown = phase;
        return 1;
    }
    return 0;
}

static int ui_getch(WINDOW *win)
{
    for (;;) {
        int ch;

        if (ui_stop)
            return ERR;
        if (ui_catch_idle())
            return KEY_RESIZE;
        ch = wgetch(win);
        if (ch == ERR)
            continue;
        if (ch != KEY_RESIZE)
            ui_note_activity();
        if (ui_shown != UI_AWAKE) {
            ui_set_mono(0);
            ui_shown = UI_AWAKE;
        }
        return ch;
    }
}

static void modal_enter(void)
{
    timeout(1000);
    curs_set(0);
}

static void modal_leave(void)
{
    curs_set(0);
    timeout(1000);
}

static void trim_inplace(char *s)
{
    char *start;
    size_t n;

    if (!s)
        return;
    start = s;
    while (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n')
        start++;
    if (start != s)
        memmove(s, start, strlen(start) + 1);
    n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' ||
                     s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = '\0';
}

static int is_root(void)
{
    return geteuid() == 0;
}

static int find_bin(const char *name, char *out, size_t outlen)
{
    static const char *dirs[] = {
        "/usr/local/sbin", "/usr/local/bin",
        "/usr/sbin", "/usr/bin", "/sbin", "/bin", NULL
    };
    int i;

    if (!name || !out || outlen == 0)
        return 0;
    for (i = 0; dirs[i]; i++) {
        int n = snprintf(out, outlen, "%s/%s", dirs[i], name);
        if (n < 0 || (size_t)n >= outlen)
            continue;
        if (access(out, X_OK) == 0)
            return 1;
    }
    out[0] = '\0';
    return 0;
}

static int valid_ifname(const char *s)
{
    size_t i, n;

    if (!s)
        return 0;
    n = strlen(s);
    if (n == 0 || n >= DCUI_IFACE_LEN)
        return 0;
    if (strcmp(s, ".") == 0 || strcmp(s, "..") == 0)
        return 0;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!(isalnum(c) || c == '.' || c == '_' || c == '-' || c == ':'))
            return 0;
    }
    return 1;
}

static int valid_ipv4(const char *s)
{
    unsigned a, b, c, d;
    int dots = 0;
    const char *p;
    char tail;

    if (!s || !s[0])
        return 0;
    for (p = s; *p; p++) {
        if (*p == '.')
            dots++;
        else if (!isdigit((unsigned char)*p))
            return 0;
    }
    if (dots != 3)
        return 0;
    if (sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4)
        return 0;
    return a <= 255 && b <= 255 && c <= 255 && d <= 255;
}

static int mask_to_prefix(const char *mask, int *prefix)
{
    unsigned a, b, c, d;
    unsigned long m, expect;
    int bits, i;

    if (!valid_ipv4(mask))
        return -1;
    if (sscanf(mask, "%u.%u.%u.%u", &a, &b, &c, &d) != 4)
        return -1;
    m = ((unsigned long)a << 24) | ((unsigned long)b << 16) |
        ((unsigned long)c << 8) | (unsigned long)d;
    bits = 0;
    for (i = 31; i >= 0; i--) {
        if (m & (1UL << i))
            bits++;
    }
    if (bits < 1 || bits > 32)
        return -1;
    if (bits == 32)
        expect = 0xFFFFFFFFUL;
    else
        expect = (0xFFFFFFFFUL << (32 - bits)) & 0xFFFFFFFFUL;
    if (m != expect)
        return -1;
    *prefix = bits;
    return 0;
}

static void child_exec(char *const argv[], int write_fd, int read_fd)
{
    signal(SIGINT, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    signal(SIGHUP, SIG_DFL);
    signal(SIGTTIN, SIG_DFL);
    signal(SIGTTOU, SIG_DFL);
    if (read_fd >= 0)
        close(read_fd);
    if (write_fd >= 0) {
        dup2(write_fd, STDOUT_FILENO);
        dup2(write_fd, STDERR_FILENO);
        if (write_fd > 2)
            close(write_fd);
    }
    setenv("SYSTEMD_PAGER", "cat", 1);
    setenv("SYSTEMD_COLORS", "0", 1);
    setenv("PAGER", "cat", 1);
    execv(argv[0], argv);
    _exit(127);
}

static int wait_status(pid_t pid, int *status)
{
    for (;;) {
        pid_t r = waitpid(pid, status, 0);
        if (r == pid)
            return 0;
        if (r < 0 && errno == EINTR) {
            if (ui_stop)
                kill(pid, SIGTERM);
            continue;
        }
        return -1;
    }
}

static int exit_code(int status)
{
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

static int run_silent(char *const argv[])
{
    pid_t pid;
    int status, devnull;

    if (!argv || !argv[0])
        return -1;
    pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        devnull = open("/dev/null", O_WRONLY);
        child_exec(argv, devnull, -1);
    }
    if (wait_status(pid, &status) != 0)
        return -1;
    return exit_code(status);
}

static int run_capture(char *const argv[], char *out, size_t outlen)
{
    int fds[2];
    int status;
    pid_t pid;
    size_t len = 0;
    char tmp[1024];

    if (!out || outlen == 0)
        return -1;
    out[0] = '\0';
    if (!argv || !argv[0])
        return -1;
    if (pipe(fds) != 0)
        return -1;
    pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return -1;
    }
    if (pid == 0)
        child_exec(argv, fds[1], fds[0]);

    close(fds[1]);
    for (;;) {
        ssize_t r = read(fds[0], tmp, sizeof tmp);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (r == 0)
            break;
        if ((size_t)r >= outlen - 1) {
            memcpy(out, tmp + ((size_t)r - (outlen - 1)), outlen - 1);
            len = outlen - 1;
            continue;
        }
        if (len + (size_t)r >= outlen - 1) {
            size_t keep = (outlen - 1) - (size_t)r;
            if (len >= keep && keep > 0)
                memmove(out, out + (len - keep), keep);
            len = (len >= keep) ? keep : 0;
        }
        memcpy(out + len, tmp, (size_t)r);
        len += (size_t)r;
    }
    out[len] = '\0';
    close(fds[0]);
    if (wait_status(pid, &status) != 0)
        return -1;
    return exit_code(status);
}

static int count_lines(const char *s, int *maxlen)
{
    int lines = 0, len = 0, max = 0;

    if (!s || !s[0]) {
        if (maxlen)
            *maxlen = 0;
        return 0;
    }
    lines = 1;
    for (; *s; s++) {
        if (*s == '\n') {
            if (len > max)
                max = len;
            len = 0;
            if (s[1])
                lines++;
        } else {
            len++;
        }
    }
    if (len > max)
        max = len;
    if (maxlen)
        *maxlen = max;
    return lines;
}

static void draw_backdrop(void)
{
    int rows, cols;

    getmaxyx(stdscr, rows, cols);
    attrset(ui_attr_text());
    erase();
    if (rows > 0 && cols > 0) {
        attrset(ui_attr_bar());
        mvhline(0, 0, ' ', cols);
        mvaddnstr(0, 1, "linux-dcui", cols > 2 ? cols - 2 : 0);
    }
    if (rows > 1 && cols > 0) {
        attrset(ui_attr_bar());
        mvhline(rows - 1, 0, ' ', cols);
        mvaddnstr(rows - 1, 1, "<Esc> Close", cols > 2 ? cols - 2 : 0);
    }
    attrset(ui_attr_text());
    refresh();
}

static int wait_too_small(void)
{
    int ch;

    erase();
    attrset(ui_attr_text());
    mvprintw(0, 0, "Terminal too small for this dialog. Resize, or press Esc.");
    refresh();
    ch = ui_getch(stdscr);
    if (ch == 27 || ch == 'q' || ch == 'Q' || ui_stop)
        return ACT_BACK;
    return KEY_RESIZE;
}

static void panel_row(WINDOW *w, int y, int attr, const char *text, int indent)
{
    int h, ww;

    getmaxyx(w, h, ww);
    if (y <= 0 || y >= h - 1 || ww < 4)
        return;
    wattrset(w, attr);
    mvwhline(w, y, 1, ' ', ww - 2);
    if (text && indent < ww - 2)
        mvwaddnstr(w, y, indent, text, ww - 2 - indent);
}

static void panel_prepare(WINDOW *w, const char *title)
{
    wbkgd(w, ui_has_color ? (chtype)COLOR_PAIR(CP_TEXT) : A_NORMAL);
    werase(w);
    wattrset(w, ui_attr_header());
    box(w, 0, 0);
    panel_row(w, 1, ui_attr_bar(), title ? title : "", 2);
}

static WINDOW *panel_open(int h, int w, const char *title)
{
    int rows, cols, y, x;
    WINDOW *win;

    getmaxyx(stdscr, rows, cols);
    if (h > rows - 2)
        h = rows - 2;
    if (w > cols - 2)
        w = cols - 2;
    if (h < 6 || w < 24)
        return NULL;
    y = (rows - h) / 2;
    x = (cols - w) / 2;
    if (y < 0)
        y = 0;
    if (x < 0)
        x = 0;
    win = newwin(h, w, y, x);
    if (!win)
        return NULL;
    keypad(win, TRUE);
    panel_prepare(win, title);
    return win;
}

static void panel_close(WINDOW *w)
{
    if (!w)
        return;
    delwin(w);
    touchwin(stdscr);
    refresh();
}

static void panel_text(WINDOW *w, int y, const char *text, int max_lines)
{
    const char *p = text ? text : "";
    int n = 0;

    while (*p && n < max_lines) {
        char line[240];
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len >= sizeof line)
            len = sizeof line - 1;
        memcpy(line, p, len);
        line[len] = '\0';
        panel_row(w, y + n, ui_attr_text(), line, 2);
        n++;
        if (!nl)
            break;
        p = nl + 1;
    }
}

static int dialog_key(const char *title, const char *body, const char *footer)
{
    modal_enter();
    for (;;) {
        int maxlen = 0, nlines, h, w, rows, cols, ch;
        WINDOW *win;

        if (ui_stop) {
            modal_leave();
            return ACT_STOP;
        }
        nlines = count_lines(body, &maxlen);
        if (nlines < 1)
            nlines = 1;
        if (nlines > 14)
            nlines = 14;
        getmaxyx(stdscr, rows, cols);
        w = maxlen + 6;
        if (footer && (int)strlen(footer) + 6 > w)
            w = (int)strlen(footer) + 6;
        if (w < 36)
            w = 36;
        if (w > 76)
            w = 76;
        if (w > cols - 2)
            w = cols - 2;
        h = nlines + 5;
        if (h < 8)
            h = 8;
        if (h > rows - 2)
            h = rows - 2;
        if (h < 7 || w < 24) {
            if (wait_too_small() == ACT_BACK) {
                modal_leave();
                return ACT_BACK;
            }
            continue;
        }
        win = panel_open(h, w, title);
        if (!win) {
            if (wait_too_small() == ACT_BACK) {
                modal_leave();
                return ACT_BACK;
            }
            continue;
        }
        panel_text(win, 3, body, h - 5);
        if (footer)
            panel_row(win, h - 2, ui_attr_header(), footer, 2);
        wrefresh(win);
        ch = ui_getch(win);
        panel_close(win);
        if (ch == KEY_RESIZE) {
            draw_backdrop();
            continue;
        }
        modal_leave();
        if (ui_stop)
            return ACT_STOP;
        return ch;
    }
}

static void dialog_flash(const char *title, const char *body)
{
    int maxlen = 0, nlines, rows, cols, h, w;
    WINDOW *win;

    nlines = count_lines(body, &maxlen);
    if (nlines < 1)
        nlines = 1;
    getmaxyx(stdscr, rows, cols);
    w = maxlen + 6;
    if (w < 36)
        w = 36;
    if (w > cols - 2)
        w = cols - 2;
    if (w > 76)
        w = 76;
    h = nlines + 4;
    if (h < 7)
        h = 7;
    if (h > rows - 2)
        h = rows - 2;
    win = panel_open(h, w, title);
    if (!win)
        return;
    panel_text(win, 3, body, h - 4);
    wrefresh(win);
    delwin(win);
}

static void tail_text(const char *src, int max_lines, char *dst, size_t dstlen)
{
    const char *p, *start;
    int lines = 0, drop;

    if (!dst || dstlen == 0)
        return;
    if (!src)
        src = "";
    for (p = src; *p; p++) {
        if (*p == '\n')
            lines++;
    }
    if (src[0] && p > src && p[-1] != '\n')
        lines++;
    start = src;
    if (lines > max_lines) {
        drop = lines - max_lines;
        for (p = src; *p && drop > 0; p++) {
            if (*p == '\n')
                drop--;
        }
        start = p;
    }
    metrics_copy(dst, dstlen, start);
}

static void format_cmd_result(int rc, const char *out, char *dst, size_t dstlen)
{
    char tail[900];

    tail_text(out, 10, tail, sizeof tail);
    trim_inplace(tail);
    if (rc == 0 && tail[0] == '\0')
        snprintf(dst, dstlen, "Completed successfully.");
    else if (rc == 0)
        snprintf(dst, dstlen, "Completed successfully.\n%s", tail);
    else if (rc < 0)
        snprintf(dst, dstlen, "The command could not be started.");
    else
        snprintf(dst, dstlen, "Command exited with status %d.\n%s", rc, tail);
}

static int menu_choose(const char *title, const char *subtitle,
                       const char *const *items, int n, int *sel)
{
    int choice = (sel && *sel >= 0 && *sel < n) ? *sel : 0;
    WINDOW *win = NULL;
    int open_h = -1, open_w = -1;

    modal_enter();
    for (;;) {
        int rows, cols, h, w, room, vis, i, ch, y0;

        if (ui_stop) {
            if (win)
                delwin(win);
            modal_leave();
            return ACT_STOP;
        }
        getmaxyx(stdscr, rows, cols);
        h = n + 6 + (subtitle && subtitle[0] ? 1 : 0);
        w = 64;
        if (h > rows - 2)
            h = rows - 2;
        if (w > cols - 2)
            w = cols - 2;
        if (h < 8 || w < 30) {
            if (win) {
                delwin(win);
                win = NULL;
                open_h = open_w = -1;
            }
            if (wait_too_small() == ACT_BACK) {
                modal_leave();
                return ACT_BACK;
            }
            continue;
        }
        if (win && (h != open_h || w != open_w)) {
            delwin(win);
            win = NULL;
            draw_backdrop();
        }
        if (!win) {
            win = panel_open(h, w, title);
            if (!win) {
                if (wait_too_small() == ACT_BACK) {
                    modal_leave();
                    return ACT_BACK;
                }
                continue;
            }
            open_h = h;
            open_w = w;
        } else {
            panel_prepare(win, title);
        }

        y0 = 3;
        if (subtitle && subtitle[0]) {
            panel_row(win, 2, ui_attr_header(), subtitle, 2);
            y0 = 4;
        }
        room = (h - 2) - y0;
        if (room < 1)
            room = 1;
        if (choice < 0)
            choice = 0;
        if (choice >= n)
            choice = n - 1;
        vis = 0;
        if (choice >= vis + room)
            vis = choice - room + 1;
        for (i = 0; i < room && vis + i < n; i++) {
            int idx = vis + i;
            int attr = (idx == choice) ? ui_attr_select() : ui_attr_text();
            panel_row(win, y0 + i, attr, items[idx], 3);
        }
        panel_row(win, h - 2, ui_attr_header(),
                  "<Up/Down> Move   <Enter> Select   <Esc> Cancel", 2);
        wrefresh(win);
        ch = ui_getch(win);
        if (ch == KEY_RESIZE) {
            delwin(win);
            win = NULL;
            open_h = open_w = -1;
            draw_backdrop();
            continue;
        }
        if (ui_stop || ch == ACT_STOP) {
            delwin(win);
            modal_leave();
            return ACT_STOP;
        }
        if (ch == 27 || ch == 'q' || ch == 'Q') {
            delwin(win);
            touchwin(stdscr);
            refresh();
            if (sel)
                *sel = choice;
            modal_leave();
            return ACT_BACK;
        }
        if (ch == KEY_F(2)) {
            delwin(win);
            touchwin(stdscr);
            refresh();
            modal_leave();
            return ACT_CLOSE;
        }
        if (ch == KEY_UP || ch == 'k') {
            if (choice > 0)
                choice--;
            continue;
        }
        if (ch == KEY_DOWN || ch == 'j') {
            if (choice + 1 < n)
                choice++;
            continue;
        }
        if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
            delwin(win);
            touchwin(stdscr);
            refresh();
            if (sel)
                *sel = choice;
            modal_leave();
            return choice;
        }
    }
}

static const char *backend_name(int be)
{
    char bin[256];

    if (be == BE_NM)
        return "NetworkManager";
    if (be == BE_NETWORKD)
        return "systemd-networkd";
    if (be == BE_IFUPDOWN) {
        if (find_bin("ifreload", bin, sizeof bin))
            return "ifupdown2";
        return "ifupdown";
    }
    return "none";
}

static int host_is_proxmox(void)
{
    return access("/usr/bin/pveversion", X_OK) == 0;
}

static int host_clustered(void)
{
    return access("/etc/pve/corosync.conf", R_OK) == 0 ||
           access("/etc/corosync/corosync.conf", R_OK) == 0;
}

static int backend_detect(void)
{
    char ctl[256], bin[256];
    int nm_on = 0, nd_on = 0;
    int proxmox = host_is_proxmox();

    if (proxmox && access("/etc/network/interfaces", R_OK) == 0 &&
        find_bin("ifup", bin, sizeof bin))
        return BE_IFUPDOWN;
    if (find_bin("systemctl", ctl, sizeof ctl)) {
        char *nm_argv[] = { ctl, "is-active", "--quiet", "NetworkManager", NULL };
        char *nd_argv[] = { ctl, "is-active", "--quiet", "systemd-networkd", NULL };
        nm_on = run_silent(nm_argv) == 0;
        nd_on = run_silent(nd_argv) == 0;
    }
    if (nm_on && find_bin("nmcli", bin, sizeof bin))
        return BE_NM;
    if (nd_on && find_bin("networkctl", bin, sizeof bin))
        return BE_NETWORKD;
    if (access("/etc/network/interfaces", R_OK) == 0 && find_bin("ifup", bin, sizeof bin))
        return BE_IFUPDOWN;
    if (find_bin("nmcli", bin, sizeof bin))
        return BE_NM;
    if (find_bin("networkctl", bin, sizeof bin))
        return BE_NETWORKD;
    return BE_NONE;
}

static int copy_regular(const char *src, const char *dst, char *err, size_t errlen)
{
    int in, out;
    char buf[4096];
    struct stat st;

    if (lstat(src, &st) != 0 || !S_ISREG(st.st_mode)) {
        snprintf(err, errlen, "%s is not a regular file.", src);
        return -1;
    }
    in = open(src, O_RDONLY | O_NOFOLLOW);
    if (in < 0) {
        snprintf(err, errlen, "Cannot read %s: %s", src, strerror(errno));
        return -1;
    }
    out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
    if (out < 0) {
        snprintf(err, errlen, "Cannot write %s: %s", dst, strerror(errno));
        close(in);
        return -1;
    }
    for (;;) {
        ssize_t n = read(in, buf, sizeof buf);
        char *p;
        ssize_t left;
        if (n < 0) {
            if (errno == EINTR)
                continue;
            snprintf(err, errlen, "Read failed: %s", strerror(errno));
            close(in);
            close(out);
            return -1;
        }
        if (n == 0)
            break;
        p = buf;
        left = n;
        while (left > 0) {
            ssize_t wr = write(out, p, (size_t)left);
            if (wr < 0) {
                if (errno == EINTR)
                    continue;
                snprintf(err, errlen, "Write failed: %s", strerror(errno));
                close(in);
                close(out);
                return -1;
            }
            left -= wr;
            p += wr;
        }
    }
    if (fsync(out) != 0) {
        snprintf(err, errlen, "fsync failed: %s", strerror(errno));
        close(in);
        close(out);
        return -1;
    }
    close(in);
    if (close(out) != 0) {
        snprintf(err, errlen, "Close failed: %s", strerror(errno));
        return -1;
    }
    return 0;
}

static int write_all(int fd, const char *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        off += (size_t)n;
    }
    return 0;
}

static int write_private_file(const char *path, const char *body, char *err, size_t errlen)
{
    char tmp[320];
    struct stat st;
    int fd, n;

    if (lstat(path, &st) == 0 && S_ISLNK(st.st_mode)) {
        snprintf(err, errlen, "Refusing to replace symlink %s.", path);
        return -1;
    }
    n = snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (n < 0 || (size_t)n >= sizeof tmp) {
        snprintf(err, errlen, "Temporary path is too long.");
        return -1;
    }
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
    if (fd < 0) {
        snprintf(err, errlen, "Cannot write %s: %s", tmp, strerror(errno));
        return -1;
    }
    if (write_all(fd, body, strlen(body)) != 0 || fsync(fd) != 0) {
        snprintf(err, errlen, "Write failed: %s", strerror(errno));
        close(fd);
        unlink(tmp);
        return -1;
    }
    if (close(fd) != 0) {
        snprintf(err, errlen, "Close failed: %s", strerror(errno));
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {
        snprintf(err, errlen, "Cannot install %s: %s", path, strerror(errno));
        unlink(tmp);
        return -1;
    }
    return 0;
}

static int nm_connection(const char *nmcli, const char *iface, char *con, size_t conlen)
{
    char *argv[] = {
        (char *)nmcli, "-g", "GENERAL.CONNECTION", "device", "show", (char *)iface, NULL
    };
    char out[256];
    size_t i;

    if (run_capture(argv, out, sizeof out) != 0)
        return -1;
    trim_inplace(out);
    if (out[0] == '\0' || strcmp(out, "--") == 0)
        return -1;
    if (strlen(out) >= conlen)
        return -1;
    for (i = 0; out[i]; i++) {
        unsigned char c = (unsigned char)out[i];
        if (c < 32 || c == 127)
            return -1;
    }
    metrics_copy(con, conlen, out);
    return 0;
}

static int apply_nm(const char *iface, int dhcp, const char *cidr,
                    const char *gw, const char *dns, char *msg, size_t msglen)
{
    char nmcli[256], con[128], cname[40], out[1200], step[1400];
    char *argv[24];
    int n, rc, have;

    if (!find_bin("nmcli", nmcli, sizeof nmcli)) {
        snprintf(msg, msglen, "nmcli was not found.");
        return -1;
    }
    have = nm_connection(nmcli, iface, con, sizeof con);
    if (have != 0) {
        snprintf(cname, sizeof cname, "dcui-%s", iface);
        n = 0;
        argv[n++] = nmcli;
        argv[n++] = "-w";
        argv[n++] = "20";
        argv[n++] = "connection";
        argv[n++] = "add";
        argv[n++] = "type";
        argv[n++] = "ethernet";
        argv[n++] = "ifname";
        argv[n++] = (char *)iface;
        argv[n++] = "con-name";
        argv[n++] = cname;
        argv[n++] = "autoconnect";
        argv[n++] = "yes";
        argv[n++] = "ipv4.method";
        argv[n++] = dhcp ? "auto" : "manual";
        if (!dhcp) {
            argv[n++] = "ipv4.addresses";
            argv[n++] = (char *)cidr;
            argv[n++] = "ipv4.gateway";
            argv[n++] = (char *)gw;
            if (dns && dns[0]) {
                argv[n++] = "ipv4.dns";
                argv[n++] = (char *)dns;
            }
        }
        argv[n] = NULL;
        rc = run_capture(argv, out, sizeof out);
        format_cmd_result(rc, out, step, sizeof step);
        snprintf(msg, msglen, "Created NetworkManager connection %s.\n%s", cname, step);
        return rc == 0 ? 0 : -1;
    }

    n = 0;
    argv[n++] = nmcli;
    argv[n++] = "-w";
    argv[n++] = "20";
    argv[n++] = "connection";
    argv[n++] = "modify";
    argv[n++] = con;
    argv[n++] = "ipv4.method";
    argv[n++] = dhcp ? "auto" : "manual";
    if (dhcp) {
        argv[n++] = "ipv4.addresses";
        argv[n++] = "";
        argv[n++] = "ipv4.gateway";
        argv[n++] = "";
    } else {
        argv[n++] = "ipv4.addresses";
        argv[n++] = (char *)cidr;
        argv[n++] = "ipv4.gateway";
        argv[n++] = (char *)gw;
        if (dns && dns[0]) {
            argv[n++] = "ipv4.dns";
            argv[n++] = (char *)dns;
        }
    }
    argv[n] = NULL;
    rc = run_capture(argv, out, sizeof out);
    if (rc != 0) {
        format_cmd_result(rc, out, msg, msglen);
        return -1;
    }
    argv[0] = nmcli;
    argv[1] = "-w";
    argv[2] = "20";
    argv[3] = "connection";
    argv[4] = "up";
    argv[5] = con;
    argv[6] = NULL;
    rc = run_capture(argv, out, sizeof out);
    format_cmd_result(rc, out, step, sizeof step);
    snprintf(msg, msglen, "Updated connection %s.\n%s", con, step);
    return rc == 0 ? 0 : -1;
}

static int apply_networkd(const char *iface, int dhcp, const char *cidr,
                          const char *gw, const char *dns, char *msg, size_t msglen)
{
    char path[256], body[512], err[512], bin[256], out[800], step[1000];
    int n, rc, reload_rc;

    if (mkdir("/etc/systemd/network", 0755) != 0 && errno != EEXIST) {
        snprintf(msg, msglen, "Cannot create /etc/systemd/network: %s", strerror(errno));
        return -1;
    }
    n = snprintf(path, sizeof path, "/etc/systemd/network/00-dcui-%s.network", iface);
    if (n < 0 || (size_t)n >= sizeof path) {
        snprintf(msg, msglen, "Network file path is too long.");
        return -1;
    }
    if (dhcp) {
        n = snprintf(body, sizeof body, "[Match]\nName=%s\n\n[Network]\nDHCP=ipv4\n", iface);
    } else if (dns && dns[0]) {
        n = snprintf(body, sizeof body,
                     "[Match]\nName=%s\n\n[Network]\nAddress=%s\nGateway=%s\nDNS=%s\n",
                     iface, cidr, gw, dns);
    } else {
        n = snprintf(body, sizeof body,
                     "[Match]\nName=%s\n\n[Network]\nAddress=%s\nGateway=%s\n",
                     iface, cidr, gw);
    }
    if (n < 0 || (size_t)n >= sizeof body) {
        snprintf(msg, msglen, "Could not format the networkd file.");
        return -1;
    }
    if (write_private_file(path, body, err, sizeof err) != 0) {
        snprintf(msg, msglen, "%s", err);
        return -1;
    }
    if (!find_bin("networkctl", bin, sizeof bin)) {
        snprintf(msg, msglen, "Wrote %s but networkctl was not found.", path);
        return -1;
    }
    {
        char *argv[] = { bin, "reload", NULL };
        reload_rc = run_capture(argv, out, sizeof out);
    }
    {
        char *argv[] = { bin, "reconfigure", (char *)iface, NULL };
        rc = run_capture(argv, out, sizeof out);
    }
    format_cmd_result(rc, out, step, sizeof step);
    snprintf(msg, msglen,
             "Wrote %s.\nnetworkctl reload status %d.\n%s\n"
             "An earlier .network match can still override this file.",
             path, reload_rc, step);
    return (reload_rc == 0 && rc == 0) ? 0 : -1;
}

static int rewrite_list_line(const char *line, const char *key, const char *iface,
                             char *out, size_t outlen)
{
    const char *p;
    char rebuilt[512];
    size_t klen, used;
    int removed = 0, kept = 0;

    klen = strlen(key);
    if (strncmp(line, key, klen) != 0)
        return 1;
    if (line[klen] != ' ' && line[klen] != '\t')
        return 1;
    p = line + klen;
    used = (size_t)snprintf(rebuilt, sizeof rebuilt, "%s", key);
    while (*p) {
        char tok[DCUI_IFACE_LEN + 8];
        size_t i = 0;
        while (*p == ' ' || *p == '\t')
            p++;
        if (!*p)
            break;
        if (*p == '#')
            return 1;
        while (*p && *p != ' ' && *p != '\t' && *p != '#' && i + 1 < sizeof tok)
            tok[i++] = *p++;
        tok[i] = '\0';
        if (*p && *p != ' ' && *p != '\t' && *p != '#')
            return 1;
        if (strcmp(tok, iface) == 0) {
            removed = 1;
            continue;
        }
        if (used + 1 + strlen(tok) >= sizeof rebuilt)
            return 1;
        rebuilt[used++] = ' ';
        memcpy(rebuilt + used, tok, strlen(tok) + 1);
        used += strlen(tok);
        kept++;
    }
    if (!removed)
        return 1;
    if (!kept)
        return 0;
    if (snprintf(out, outlen, "%s", rebuilt) < 0)
        return 1;
    return 2;
}

static int is_target_stanza(const char *line, const char *iface)
{
    char expect[80];
    size_t n;
    int wr = snprintf(expect, sizeof expect, "iface %s inet", iface);

    if (wr < 0 || (size_t)wr >= sizeof expect)
        return 0;
    n = (size_t)wr;
    if (strncmp(line, expect, n) != 0)
        return 0;
    if (line[n] == '6')
        return 0;
    return line[n] == '\0' || line[n] == ' ' || line[n] == '\t';
}

static int rewrite_interfaces(const char *iface, int dhcp, const char *ip,
                              const char *mask, const char *gw, const char *dns,
                              char *err, size_t errlen)
{
    const char *path = "/etc/network/interfaces";
    const char *backup = "/etc/network/interfaces.dcui.bak";
    const char *tmp = "/etc/network/interfaces.dcui.tmp";
    const char *keys[] = { "auto", "allow-hotplug", "allow-auto", NULL };
    char *buf = NULL;
    size_t got = 0, cap;
    int fd, in, dropping = 0, wrote = 0, rc = -1;
    struct stat st;
    FILE *out = NULL;
    char *p;

    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        snprintf(err, errlen, "%s is not a regular file.", path);
        return -1;
    }
    if (st.st_size < 0 || st.st_size > 256 * 1024) {
        snprintf(err, errlen, "%s is too large to edit safely.", path);
        return -1;
    }
    if (copy_regular(path, backup, err, errlen) != 0)
        return -1;

    in = open(path, O_RDONLY | O_NOFOLLOW);
    if (in < 0) {
        snprintf(err, errlen, "Cannot read %s: %s", path, strerror(errno));
        return -1;
    }
    cap = (size_t)st.st_size;
    buf = malloc(cap + 1);
    if (!buf) {
        snprintf(err, errlen, "Out of memory.");
        close(in);
        return -1;
    }
    while (got < cap) {
        ssize_t n = read(in, buf + got, cap - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            snprintf(err, errlen, "Read failed: %s", strerror(errno));
            free(buf);
            close(in);
            return -1;
        }
        if (n == 0)
            break;
        got += (size_t)n;
    }
    buf[got] = '\0';
    close(in);

    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
    if (fd < 0) {
        snprintf(err, errlen, "Cannot write %s: %s", tmp, strerror(errno));
        free(buf);
        return -1;
    }
    out = fdopen(fd, "w");
    if (!out) {
        snprintf(err, errlen, "Cannot open temporary file.");
        close(fd);
        unlink(tmp);
        free(buf);
        return -1;
    }

    p = buf;
    while (*p) {
        char *nl = strchr(p, '\n');
        char rewritten[512];
        int kind = 1, k;
        size_t len;

        if (nl)
            *nl = '\0';
        len = strlen(p);
        if (len && p[len - 1] == '\r')
            p[len - 1] = '\0';

        if (dropping) {
            if (p[0] == '\0' || p[0] == '#' || p[0] == ' ' || p[0] == '\t')
                goto next_line;
            dropping = 0;
        }
        if (is_target_stanza(p, iface)) {
            dropping = 1;
            goto next_line;
        }
        for (k = 0; keys[k]; k++) {
            kind = rewrite_list_line(p, keys[k], iface, rewritten, sizeof rewritten);
            if (kind != 1)
                break;
        }
        if (kind == 0)
            goto next_line;
        if (fprintf(out, "%s\n", (kind == 2) ? rewritten : p) < 0) {
            snprintf(err, errlen, "Write failed while editing interfaces.");
            goto fail;
        }
        wrote = 1;
    next_line:
        if (!nl)
            break;
        p = nl + 1;
    }

    if (wrote && fprintf(out, "\n") < 0) {
        snprintf(err, errlen, "Write failed while editing interfaces.");
        goto fail;
    }
    if (dhcp) {
        if (fprintf(out, "auto %s\niface %s inet dhcp\n", iface, iface) < 0) {
            snprintf(err, errlen, "Write failed while editing interfaces.");
            goto fail;
        }
    } else {
        if (fprintf(out, "auto %s\niface %s inet static\n    address %s\n    netmask %s\n    gateway %s\n",
                    iface, iface, ip, mask, gw) < 0) {
            snprintf(err, errlen, "Write failed while editing interfaces.");
            goto fail;
        }
        if (dns && dns[0] && fprintf(out, "    dns-nameservers %s\n", dns) < 0) {
            snprintf(err, errlen, "Write failed while editing interfaces.");
            goto fail;
        }
    }
    if (fflush(out) != 0 || fsync(fileno(out)) != 0) {
        snprintf(err, errlen, "Could not flush %s.", tmp);
        goto fail;
    }
    if (fclose(out) != 0) {
        out = NULL;
        snprintf(err, errlen, "Could not close %s.", tmp);
        unlink(tmp);
        free(buf);
        return -1;
    }
    out = NULL;
    if (rename(tmp, path) != 0) {
        snprintf(err, errlen, "Cannot replace %s: %s", path, strerror(errno));
        unlink(tmp);
        free(buf);
        return -1;
    }
    free(buf);
    snprintf(err, errlen, "Updated %s (backup %s).", path, backup);
    return 0;

fail:
    if (out)
        fclose(out);
    unlink(tmp);
    free(buf);
    return rc;
}

static const char *skip_ws(const char *s)
{
    while (*s == ' ' || *s == '\t')
        s++;
    return s;
}

static int is_stanza_break(const char *line)
{
    const char *p;

    if (line[0] == '\0' || line[0] == '#' || line[0] == ' ' || line[0] == '\t')
        return 0;
    p = skip_ws(line);
    if (strncmp(p, "iface ", 6) == 0)
        return 1;
    if (strncmp(p, "auto ", 5) == 0 || strcmp(p, "auto") == 0)
        return 1;
    if (strncmp(p, "allow-", 6) == 0)
        return 1;
    if (strncmp(p, "source ", 7) == 0 || strncmp(p, "source-directory ", 17) == 0)
        return 1;
    if (strncmp(p, "mapping ", 8) == 0)
        return 1;
    return 0;
}

static const char *option_value(const char *line, const char *key)
{
    const char *p = skip_ws(line);
    size_t n = strlen(key);

    if (strncmp(p, key, n) != 0)
        return NULL;
    if (p[n] != ' ' && p[n] != '\t')
        return NULL;
    p += n;
    while (*p == ' ' || *p == '\t')
        p++;
    return p;
}

static int token_has(const char *list, const char *iface)
{
    const char *p = list ? list : "";

    while (*p) {
        char tok[DCUI_IFACE_LEN + 8];
        size_t i = 0;

        while (*p == ' ' || *p == '\t')
            p++;
        if (*p == '\0' || *p == '#')
            break;
        while (*p && *p != ' ' && *p != '\t' && *p != '#' && i + 1 < sizeof tok)
            tok[i++] = *p++;
        tok[i] = '\0';
        if (*p && *p != ' ' && *p != '\t' && *p != '#')
            return 0;
        if (strcmp(tok, iface) == 0)
            return 1;
    }
    return 0;
}

static void scan_iface_role(const char *buf, const char *iface,
                            int *found, int *has_bridge, int *is_port)
{
    const char *p = buf;
    int in = 0;

    *found = 0;
    *has_bridge = 0;
    *is_port = 0;
    while (*p) {
        char line[512];
        const char *nl = strchr(p, '\n');
        const char *ports;
        size_t len = nl ? (size_t)(nl - p) : strlen(p);

        if (len >= sizeof line)
            len = sizeof line - 1;
        memcpy(line, p, len);
        line[len] = '\0';
        if (len && line[len - 1] == '\r')
            line[len - 1] = '\0';
        if (in && is_stanza_break(line))
            in = 0;
        if (!in && is_target_stanza(line, iface)) {
            in = 1;
            *found = 1;
        }
        ports = option_value(line, "bridge-ports");
        if (ports) {
            if (in)
                *has_bridge = 1;
            else if (token_has(ports, iface))
                *is_port = 1;
        }
        if (!nl)
            break;
        p = nl + 1;
    }
}

static int emit_missing_options(FILE *out, int saw_addr, int saw_gw, int saw_dns,
                                const char *ip, int prefix, const char *gw, const char *dns)
{
    if (!saw_addr && fprintf(out, "    address %s/%d\n", ip, prefix) < 0)
        return -1;
    if (!saw_gw && gw && gw[0] && fprintf(out, "    gateway %s\n", gw) < 0)
        return -1;
    if (!saw_dns && dns && dns[0] && fprintf(out, "    dns-nameservers %s\n", dns) < 0)
        return -1;
    return 0;
}

/* Rewrite address, gateway, and DNS inside an existing inet stanza.
   bridge-ports, bond, and VLAN lines stay. Returns -2 when the stanza is absent. */
static int update_static_stanza(const char *iface, const char *ip, int prefix,
                                const char *gw, const char *dns, int *was_bridge,
                                char *err, size_t errlen)
{
    const char *path = "/etc/network/interfaces";
    const char *backup = "/etc/network/interfaces.dcui.bak";
    const char *tmp = "/etc/network/interfaces.dcui.tmp";
    char *buf = NULL;
    size_t got = 0, cap;
    int fd, in_fd, found = 0, has_bridge = 0, is_port = 0;
    int in = 0, saw_addr = 0, saw_gw = 0, saw_dns = 0, rc = -1;
    struct stat st;
    FILE *out = NULL;
    char *p;

    if (was_bridge)
        *was_bridge = 0;
    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        snprintf(err, errlen, "%s is not a regular file.", path);
        return -1;
    }
    if (st.st_size < 0 || st.st_size > 256 * 1024) {
        snprintf(err, errlen, "%s is too large to edit safely.", path);
        return -1;
    }
    in_fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (in_fd < 0) {
        snprintf(err, errlen, "Cannot read %s: %s", path, strerror(errno));
        return -1;
    }
    cap = (size_t)st.st_size;
    buf = malloc(cap + 1);
    if (!buf) {
        snprintf(err, errlen, "Out of memory.");
        close(in_fd);
        return -1;
    }
    while (got < cap) {
        ssize_t n = read(in_fd, buf + got, cap - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            snprintf(err, errlen, "Read failed: %s", strerror(errno));
            free(buf);
            close(in_fd);
            return -1;
        }
        if (n == 0)
            break;
        got += (size_t)n;
    }
    buf[got] = '\0';
    close(in_fd);
    if (got != cap) {
        snprintf(err, errlen, "Short read of /etc/network/interfaces.");
        free(buf);
        return -1;
    }
    scan_iface_role(buf, iface, &found, &has_bridge, &is_port);
    if (was_bridge)
        *was_bridge = has_bridge;
    if (is_port) {
        snprintf(err, errlen,
                 "%s is a bridge port. Set the address on the bridge that lists it, usually vmbr0.",
                 iface);
        free(buf);
        return -1;
    }
    if (!found) {
        free(buf);
        return -2;
    }

    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
    if (fd < 0) {
        snprintf(err, errlen, "Cannot write %s: %s", tmp, strerror(errno));
        free(buf);
        return -1;
    }
    out = fdopen(fd, "w");
    if (!out) {
        snprintf(err, errlen, "Cannot open temporary file.");
        close(fd);
        unlink(tmp);
        free(buf);
        return -1;
    }

    p = buf;
    in = 0;
    found = 0;
    while (*p) {
        char line[512];
        char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        int truncated = 0;

        if (len >= sizeof line) {
            len = sizeof line - 1;
            truncated = 1;
        }
        memcpy(line, p, len);
        line[len] = '\0';
        if (!truncated && len && line[len - 1] == '\r')
            line[len - 1] = '\0';

        if (in && is_stanza_break(line)) {
            if (emit_missing_options(out, saw_addr, saw_gw, saw_dns, ip, prefix, gw, dns) != 0) {
                snprintf(err, errlen, "Write failed while editing interfaces.");
                goto fail_upd;
            }
            in = 0;
        }
        if (truncated) {
            size_t raw = nl ? (size_t)(nl - p) : strlen(p);
            if (fwrite(p, 1, raw, out) != raw || (nl && fputc('\n', out) == EOF)) {
                snprintf(err, errlen, "Write failed while editing interfaces.");
                goto fail_upd;
            }
            goto next_upd;
        }
        if (!in && is_target_stanza(line, iface)) {
            in = 1;
            found = 1;
            saw_addr = saw_gw = saw_dns = 0;
            if (fprintf(out, "iface %s inet static\n", iface) < 0) {
                snprintf(err, errlen, "Write failed while editing interfaces.");
                goto fail_upd;
            }
            goto next_upd;
        }
        if (in) {
            if (option_value(line, "address")) {
                if (!saw_addr && fprintf(out, "    address %s/%d\n", ip, prefix) < 0) {
                    snprintf(err, errlen, "Write failed while editing interfaces.");
                    goto fail_upd;
                }
                saw_addr = 1;
                goto next_upd;
            }
            if (option_value(line, "netmask"))
                goto next_upd;
            if (option_value(line, "gateway")) {
                if (!saw_gw && gw && gw[0] && fprintf(out, "    gateway %s\n", gw) < 0) {
                    snprintf(err, errlen, "Write failed while editing interfaces.");
                    goto fail_upd;
                }
                saw_gw = 1;
                goto next_upd;
            }
            if (option_value(line, "dns-nameservers") || option_value(line, "dns-nameserver")) {
                if (dns && dns[0]) {
                    if (!saw_dns && fprintf(out, "    dns-nameservers %s\n", dns) < 0) {
                        snprintf(err, errlen, "Write failed while editing interfaces.");
                        goto fail_upd;
                    }
                } else if (fprintf(out, "%s\n", line) < 0) {
                    snprintf(err, errlen, "Write failed while editing interfaces.");
                    goto fail_upd;
                }
                saw_dns = 1;
                goto next_upd;
            }
        }
        if (fprintf(out, "%s\n", line) < 0) {
            snprintf(err, errlen, "Write failed while editing interfaces.");
            goto fail_upd;
        }
    next_upd:
        if (!nl)
            break;
        p = nl + 1;
    }
    if (in && emit_missing_options(out, saw_addr, saw_gw, saw_dns, ip, prefix, gw, dns) != 0) {
        snprintf(err, errlen, "Write failed while editing interfaces.");
        goto fail_upd;
    }
    if (fflush(out) != 0 || fsync(fileno(out)) != 0) {
        snprintf(err, errlen, "Could not flush %s.", tmp);
        goto fail_upd;
    }
    if (fclose(out) != 0) {
        out = NULL;
        snprintf(err, errlen, "Could not close %s.", tmp);
        unlink(tmp);
        free(buf);
        return -1;
    }
    out = NULL;
    free(buf);
    buf = NULL;
    if (!found) {
        unlink(tmp);
        return -2;
    }
    if (copy_regular(path, backup, err, errlen) != 0) {
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {
        snprintf(err, errlen, "Cannot replace %s: %s", path, strerror(errno));
        unlink(tmp);
        return -1;
    }
    snprintf(err, errlen, "Updated %s (backup %s). Bridge, bond, and VLAN lines were kept.",
             path, backup);
    return 0;

fail_upd:
    if (out)
        fclose(out);
    unlink(tmp);
    free(buf);
    return rc;
}

static int run_ifreload(char *out, size_t outlen)
{
    char bin[256];
    char *argv[3];
    int rc;

    if (!find_bin("ifreload", bin, sizeof bin))
        return 1;
    argv[0] = bin;
    argv[1] = "-a";
    argv[2] = NULL;
    rc = run_capture(argv, out, outlen);
    return rc == 0 ? 0 : -1;
}

static int bounce_ifup(const char *iface, char *out, size_t outlen)
{
    char ifup[256], ifdown[256], down_out[500], up_out[500];
    int down_rc = 0, up_rc;

    down_out[0] = '\0';
    up_out[0] = '\0';
    if (!find_bin("ifup", ifup, sizeof ifup)) {
        snprintf(out, outlen, "ifup was not found.");
        return -1;
    }
    if (find_bin("ifdown", ifdown, sizeof ifdown)) {
        char *argv[] = { ifdown, (char *)iface, NULL };
        down_rc = run_capture(argv, down_out, sizeof down_out);
    }
    {
        char *argv[] = { ifup, (char *)iface, NULL };
        up_rc = run_capture(argv, up_out, sizeof up_out);
    }
    snprintf(out, outlen, "ifdown status %d\n%.*s\nifup status %d\n%.*s",
             down_rc, 240, down_out, up_rc, 240, up_out);
    return up_rc == 0 ? 0 : -1;
}

static int apply_ifupdown(const char *iface, int dhcp, const char *ip,
                          const char *mask, const char *gw, const char *dns,
                          char *msg, size_t msglen)
{
    char err[512], brought[700], restored[256], reload[800];
    int rc, prefix = 24, was_bridge = 0, reloaded;

    if (!dhcp) {
        if (mask_to_prefix(mask, &prefix) != 0) {
            snprintf(msg, msglen, "Invalid netmask.");
            return -1;
        }
        rc = update_static_stanza(iface, ip, prefix, gw, dns, &was_bridge, err, sizeof err);
        if (rc == -2) {
            if (host_is_proxmox()) {
                snprintf(msg, msglen,
                         "No inet stanza for %s in /etc/network/interfaces.\n"
                         "Refusing to invent a Proxmox management interface.",
                         iface);
                return -1;
            }
            rc = rewrite_interfaces(iface, 0, ip, mask, gw, dns, err, sizeof err);
            was_bridge = 0;
        }
    } else {
        char *buf = NULL;
        int found = 0, has_bridge = 0, is_port = 0;
        struct stat st;

        if (lstat("/etc/network/interfaces", &st) == 0 && S_ISREG(st.st_mode) &&
            st.st_size > 0 && st.st_size <= 256 * 1024) {
            int fd = open("/etc/network/interfaces", O_RDONLY | O_NOFOLLOW);
            if (fd >= 0) {
                buf = malloc((size_t)st.st_size + 1);
                if (buf) {
                    size_t got = 0;
                    while (got < (size_t)st.st_size) {
                        ssize_t n = read(fd, buf + got, (size_t)st.st_size - got);
                        if (n < 0) {
                            if (errno == EINTR)
                                continue;
                            break;
                        }
                        if (n == 0)
                            break;
                        got += (size_t)n;
                    }
                    buf[got] = '\0';
                    if (got != (size_t)st.st_size) {
                        free(buf);
                        close(fd);
                        snprintf(msg, msglen, "Could not read /etc/network/interfaces.");
                        return -1;
                    }
                    scan_iface_role(buf, iface, &found, &has_bridge, &is_port);
                    (void)found;
                    free(buf);
                }
                close(fd);
            }
        }
        if (is_port) {
            snprintf(msg, msglen,
                     "%s is a bridge port. Set the address on the bridge that lists it, usually vmbr0.",
                     iface);
            return -1;
        }
        if (has_bridge) {
            snprintf(msg, msglen,
                     "Refusing to switch bridge %s to DHCP. That removes the host address the guests share.",
                     iface);
            return -1;
        }
        rc = rewrite_interfaces(iface, 1, ip, mask, gw, dns, err, sizeof err);
    }
    if (rc != 0) {
        snprintf(msg, msglen, "%s", err);
        return -1;
    }

    reloaded = run_ifreload(reload, sizeof reload);
    if (reloaded == 0) {
        snprintf(msg, msglen, "%s\nifreload -a completed.\n%s", err, reload);
        return 0;
    }
    if (reloaded < 0) {
        if (copy_regular("/etc/network/interfaces.dcui.bak",
                         "/etc/network/interfaces", restored, sizeof restored) == 0)
            run_ifreload(restored, sizeof restored);
        snprintf(msg, msglen,
                 "%s\nifreload failed.\n%s\nRestored the previous interfaces file.",
                 err, reload);
        return -1;
    }
    if (was_bridge || host_is_proxmox()) {
        snprintf(msg, msglen,
                 "%s\nifreload is not installed, so the bridge was left running.\n"
                 "Reboot the host to apply this change.",
                 err);
        return 0;
    }
    rc = bounce_ifup(iface, brought, sizeof brought);
    if (rc != 0) {
        if (copy_regular("/etc/network/interfaces.dcui.bak",
                         "/etc/network/interfaces", restored, sizeof restored) == 0)
            bounce_ifup(iface, restored, sizeof restored);
        snprintf(msg, msglen, "%s\n%s\nRestored the previous interfaces file after ifup failed.",
                 err, brought);
        return -1;
    }
    snprintf(msg, msglen, "%s\n%s", err, brought);
    return 0;
}

static int apply_settings(const metrics_t *m, const net_form_t *f, int be,
                          char *msg, size_t msglen)
{
    const char *iface = m->ifaces[f->iface_idx].name;
    char cidr[32];
    int prefix = 24;

    if (!valid_ifname(iface)) {
        snprintf(msg, msglen, "Interface name is not usable.");
        return -1;
    }
    cidr[0] = '\0';
    if (!f->dhcp) {
        if (mask_to_prefix(f->mask, &prefix) != 0) {
            snprintf(msg, msglen, "Invalid netmask.");
            return -1;
        }
        snprintf(cidr, sizeof cidr, "%s/%d", f->ip, prefix);
    }
    if (be == BE_NM)
        return apply_nm(iface, f->dhcp, cidr, f->gw, f->dns, msg, msglen);
    if (be == BE_NETWORKD)
        return apply_networkd(iface, f->dhcp, cidr, f->gw, f->dns, msg, msglen);
    if (be == BE_IFUPDOWN)
        return apply_ifupdown(iface, f->dhcp, f->ip, f->mask, f->gw, f->dns, msg, msglen);
    snprintf(msg, msglen,
             "No supported network backend found.\n"
             "Use NetworkManager, systemd-networkd, or ifupdown.");
    return -1;
}

static void form_load_iface(net_form_t *f, const metrics_t *m)
{
    const net_iface_t *n;

    if (m->iface_count <= 0) {
        f->iface_idx = -1;
        return;
    }
    if (f->iface_idx < 0 || f->iface_idx >= m->iface_count)
        f->iface_idx = (m->primary >= 0) ? m->primary : 0;
    n = &m->ifaces[f->iface_idx];
    metrics_copy(f->ip, sizeof f->ip, n->ipv4);
    metrics_copy(f->mask, sizeof f->mask, n->netmask);
    if (n->gateway[0])
        metrics_copy(f->gw, sizeof f->gw, n->gateway);
    else if (m->gateway[0] && m->primary == f->iface_idx)
        metrics_copy(f->gw, sizeof f->gw, m->gateway);
    else
        f->gw[0] = '\0';
    f->dhcp = f->ip[0] ? 0 : 1;
    f->cur = 0;
}

static char *form_slot(net_form_t *f, size_t *cap)
{
    if (f->field == FF_IP) {
        *cap = sizeof f->ip;
        return f->ip;
    }
    if (f->field == FF_MASK) {
        *cap = sizeof f->mask;
        return f->mask;
    }
    if (f->field == FF_GW) {
        *cap = sizeof f->gw;
        return f->gw;
    }
    if (f->field == FF_DNS) {
        *cap = sizeof f->dns;
        return f->dns;
    }
    *cap = 0;
    return NULL;
}

static void field_insert(char *s, size_t cap, int *cur, char ch)
{
    size_t n = strlen(s);
    if (n + 1 >= cap || *cur < 0)
        return;
    if (*cur > (int)n)
        *cur = (int)n;
    memmove(s + *cur + 1, s + *cur, n - (size_t)*cur + 1);
    s[*cur] = ch;
    (*cur)++;
}

static void field_backspace(char *s, int *cur)
{
    size_t n = strlen(s);
    if (*cur <= 0)
        return;
    if (*cur > (int)n)
        *cur = (int)n;
    memmove(s + *cur - 1, s + *cur, n - (size_t)*cur + 1);
    (*cur)--;
}

static void field_delete(char *s, int *cur)
{
    size_t n = strlen(s);
    if (*cur < 0 || (size_t)*cur >= n)
        return;
    memmove(s + *cur, s + *cur + 1, n - (size_t)*cur);
}

static void form_place_cur(net_form_t *f)
{
    size_t cap = 0;
    char *slot = form_slot(f, &cap);
    f->cur = slot ? (int)strlen(slot) : 0;
}

static int form_validate(const net_form_t *f, const metrics_t *m, char *err, size_t errlen)
{
    int prefix;

    if (f->iface_idx < 0 || f->iface_idx >= m->iface_count) {
        snprintf(err, errlen, "No interface selected.");
        return -1;
    }
    if (!valid_ifname(m->ifaces[f->iface_idx].name)) {
        snprintf(err, errlen, "Interface name is not usable.");
        return -1;
    }
    if (f->dhcp)
        return 0;
    if (!valid_ipv4(f->ip)) {
        snprintf(err, errlen, "Enter a valid IPv4 address.");
        return -1;
    }
    if (mask_to_prefix(f->mask, &prefix) != 0) {
        snprintf(err, errlen, "Enter a contiguous IPv4 netmask.");
        return -1;
    }
    if (!valid_ipv4(f->gw)) {
        snprintf(err, errlen, "Enter a valid gateway address.");
        return -1;
    }
    if (f->dns[0] && !valid_ipv4(f->dns)) {
        snprintf(err, errlen, "DNS must be one IPv4 address, or empty.");
        return -1;
    }
    return 0;
}

static void form_draw_row(WINDOW *w, int y, const char *label, const char *value,
                          int selected, int cursor, int edit, int dimmed)
{
    int h, ww, vattr, cx;

    getmaxyx(w, h, ww);
    if (y <= 1 || y >= h - 1 || ww < 40)
        return;
    (void)dimmed;
    wattrset(w, ui_attr_text());
    mvwhline(w, y, 1, ' ', ww - 2);
    mvwaddnstr(w, y, 2, label, 14);
    if (selected)
        vattr = ui_attr_select();
    else if (dimmed)
        vattr = ui_attr_dim();
    else
        vattr = ui_attr_value();
    wattrset(w, vattr);
    mvwhline(w, y, 18, ' ', 22);
    if (value)
        mvwaddnstr(w, y, 18, value, 22);
    if (selected && edit) {
        int vlen = value ? (int)strlen(value) : 0;
        if (cursor > vlen)
            cursor = vlen;
        if (cursor < 0)
            cursor = 0;
        cx = 18 + cursor;
        if (cx > 39)
            cx = 39;
        curs_set(1);
        wmove(w, y, cx);
    }
}

static int configure_network(metrics_t *m)
{
    net_form_t form;
    int be;
    WINDOW *win = NULL;

    if (m->iface_count <= 0) {
        dialog_key("Configure Management Network",
                   "No active non-loopback interface was found.",
                   "<Esc> Close");
        return 0;
    }
    memset(&form, 0, sizeof form);
    form.iface_idx = (m->primary >= 0) ? m->primary : 0;
    form_load_iface(&form, m);
    form.field = FF_IFACE;
    be = backend_detect();
    modal_enter();

    for (;;) {
        int rows, cols, h = 18, w = 70, ch;
        char subtitle[160], mode[16], hint[160];
        const char *iface = m->ifaces[form.iface_idx].name;

        if (ui_stop) {
            if (win)
                delwin(win);
            modal_leave();
            return ACT_STOP;
        }
        getmaxyx(stdscr, rows, cols);
        if (h > rows - 2)
            h = rows - 2;
        if (w > cols - 2)
            w = cols - 2;
        if (h < 16 || w < 50) {
            if (win) {
                delwin(win);
                win = NULL;
            }
            if (wait_too_small() == ACT_BACK) {
                modal_leave();
                return ACT_BACK;
            }
            continue;
        }
        if (!win) {
            win = panel_open(h, w, "Configure Management Network");
            if (!win) {
                if (wait_too_small() == ACT_BACK) {
                    modal_leave();
                    return ACT_BACK;
                }
                continue;
            }
        } else {
            panel_prepare(win, "Configure Management Network");
        }
        snprintf(subtitle, sizeof subtitle, "Backend: %s", backend_name(be));
        panel_row(win, 2, ui_attr_header(), subtitle, 2);
        snprintf(mode, sizeof mode, "%s", form.dhcp ? "DHCP" : "Static");
        form_draw_row(win, 4, "Interface", iface, form.field == FF_IFACE, 0, 0, 0);
        form_draw_row(win, 5, "Mode", mode, form.field == FF_MODE, 0, 0, 0);
        form_draw_row(win, 6, "IPv4", form.ip, form.field == FF_IP, form.cur, 1, form.dhcp);
        form_draw_row(win, 7, "Netmask", form.mask, form.field == FF_MASK, form.cur, 1, form.dhcp);
        form_draw_row(win, 8, "Gateway", form.gw, form.field == FF_GW, form.cur, 1, form.dhcp);
        form_draw_row(win, 9, "DNS", form.dns, form.field == FF_DNS, form.cur, 1, form.dhcp);
        if (form.error[0])
            panel_row(win, h - 5, ui_attr_select(), form.error, 2);
        else if (form.dhcp)
            panel_row(win, h - 5, ui_attr_header(), "DHCP mode ignores the address fields.", 2);
        else
            panel_row(win, h - 5, ui_attr_header(), "Static mode applies the address fields.", 2);
        snprintf(hint, sizeof hint, "Left/Right changes interface and mode.");
        panel_row(win, h - 4, ui_attr_text(), hint, 2);
        panel_row(win, h - 2, ui_attr_header(),
                  "<Tab> Next   <Enter> Apply   <Esc> Cancel", 2);
        if (form.field < FF_IP)
            curs_set(0);
        wrefresh(win);

        ch = ui_getch(win);
        if (ch == KEY_RESIZE) {
            delwin(win);
            win = NULL;
            draw_backdrop();
            continue;
        }
        if (ui_stop) {
            delwin(win);
            modal_leave();
            return ACT_STOP;
        }
        if (ch == 27 || ch == 'q' || ch == 'Q') {
            delwin(win);
            touchwin(stdscr);
            refresh();
            modal_leave();
            return 0;
        }
        if (ch == KEY_F(2)) {
            delwin(win);
            touchwin(stdscr);
            refresh();
            modal_leave();
            return ACT_CLOSE;
        }
        if (ch == '\t' || ch == KEY_DOWN) {
            form.field = (form.field + 1) % FF_COUNT;
            form_place_cur(&form);
            continue;
        }
        if (ch == KEY_UP || ch == KEY_BTAB) {
            form.field = (form.field + FF_COUNT - 1) % FF_COUNT;
            form_place_cur(&form);
            continue;
        }
        if (form.field == FF_IFACE && (ch == KEY_LEFT || ch == KEY_RIGHT)) {
            if (ch == KEY_RIGHT)
                form.iface_idx = (form.iface_idx + 1) % m->iface_count;
            else
                form.iface_idx = (form.iface_idx + m->iface_count - 1) % m->iface_count;
            form_load_iface(&form, m);
            continue;
        }
        if (form.field == FF_MODE &&
            (ch == KEY_LEFT || ch == KEY_RIGHT || ch == ' ')) {
            form.dhcp = !form.dhcp;
            continue;
        }
        if (form.field >= FF_IP) {
            size_t cap = 0;
            char *slot = form_slot(&form, &cap);
            if (!slot)
                continue;
            if (ch == KEY_BACKSPACE || ch == 127 || ch == 8)
                field_backspace(slot, &form.cur);
            else if (ch == KEY_DC)
                field_delete(slot, &form.cur);
            else if (ch == KEY_LEFT && form.cur > 0)
                form.cur--;
            else if (ch == KEY_RIGHT && form.cur < (int)strlen(slot))
                form.cur++;
            else if (ch == KEY_HOME)
                form.cur = 0;
            else if (ch == KEY_END)
                form.cur = (int)strlen(slot);
            else if ((ch >= '0' && ch <= '9') || ch == '.')
                field_insert(slot, cap, &form.cur, (char)ch);
        }
        if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
            char body[960];
            char result[1600];
            const char *extra = "";
            const char *cluster = "";
            int prefix = 0;
            int yes;
            form.error[0] = '\0';
            if (form_validate(&form, m, form.error, sizeof form.error) != 0)
                continue;
            if (!is_root()) {
                metrics_copy(form.error, sizeof form.error,
                             "Root privileges are required to apply network settings.");
                continue;
            }
            if (be == BE_NONE) {
                metrics_copy(form.error, sizeof form.error,
                             "No supported network backend found.");
                continue;
            }
            if (be == BE_IFUPDOWN && host_is_proxmox())
                extra = "Bridge, bond, and VLAN lines in the stanza are kept.\n";
            if (host_clustered())
                cluster = "This host is in a cluster. Changing the management address after join is unsupported.\n\n";
            if (form.dhcp) {
                snprintf(body, sizeof body,
                         "Apply DHCP to %s using %s?\n\n%s%s"
                         "This changes the live network configuration.",
                         iface, backend_name(be), extra, cluster);
            } else {
                mask_to_prefix(form.mask, &prefix);
                snprintf(body, sizeof body,
                         "Apply static addressing to %s using %s?\n\n"
                         "Address  %s/%d\nGateway  %s\nDNS      %s\n\n"
                         "%s%s"
                         "This changes the live network configuration.",
                         iface, backend_name(be), form.ip, prefix, form.gw,
                         form.dns[0] ? form.dns : "(unchanged)", extra, cluster);
            }
            delwin(win);
            win = NULL;
            touchwin(stdscr);
            refresh();
            yes = dialog_key("Apply Network Settings", body, "[Y] Apply    [N] Back");
            if (ui_stop) {
                modal_leave();
                return ACT_STOP;
            }
            if (yes == KEY_F(2)) {
                modal_leave();
                return ACT_CLOSE;
            }
            if (yes != 'y' && yes != 'Y') {
                modal_enter();
                continue;
            }
            dialog_flash("Apply Network Settings", "Applying network settings...");
            if (apply_settings(m, &form, be, result, sizeof result) == 0)
                metrics_refresh(m);
            dialog_key("Apply Network Settings", result, "<Esc> Close");
            modal_leave();
            return ui_stop ? ACT_STOP : 0;
        }
    }
}

static const net_iface_t *primary_iface(const metrics_t *m)
{
    if (m->primary >= 0 && m->primary < m->iface_count)
        return &m->ifaces[m->primary];
    if (m->iface_count > 0)
        return &m->ifaces[0];
    return NULL;
}

static int restart_one(const char *iface, char *msg, size_t msglen)
{
    int be = backend_detect();
    char bin[256], out[1200], step[1400];
    int rc;

    if (!valid_ifname(iface)) {
        snprintf(msg, msglen, "Interface name is not usable.");
        return -1;
    }
    if (be == BE_NM) {
        int down_rc;
        if (!find_bin("nmcli", bin, sizeof bin)) {
            snprintf(msg, msglen, "nmcli was not found.");
            return -1;
        }
        {
            char *argv[] = { bin, "-w", "20", "device", "disconnect", (char *)iface, NULL };
            down_rc = run_capture(argv, out, sizeof out);
        }
        {
            char *argv[] = { bin, "-w", "20", "device", "connect", (char *)iface, NULL };
            rc = run_capture(argv, out, sizeof out);
        }
        format_cmd_result(rc, out, step, sizeof step);
        snprintf(msg, msglen, "Bounced %s with NetworkManager.\ndisconnect status %d.\n%s",
                 iface, down_rc, step);
        return rc == 0 ? 0 : -1;
    }
    if (be == BE_NETWORKD) {
        int reload_rc;
        if (!find_bin("networkctl", bin, sizeof bin)) {
            snprintf(msg, msglen, "networkctl was not found.");
            return -1;
        }
        {
            char *argv[] = { bin, "reload", NULL };
            reload_rc = run_capture(argv, out, sizeof out);
        }
        {
            char *argv[] = { bin, "reconfigure", (char *)iface, NULL };
            rc = run_capture(argv, out, sizeof out);
        }
        format_cmd_result(rc, out, step, sizeof step);
        snprintf(msg, msglen, "Reconfigured %s.\nreload status %d.\n%s", iface, reload_rc, step);
        return rc == 0 ? 0 : -1;
    }
    if (be == BE_IFUPDOWN) {
        int reloaded = run_ifreload(out, sizeof out);
        if (reloaded == 0) {
            snprintf(msg, msglen, "Reloaded the network with ifreload.\n%s", out);
            return 0;
        }
        if (reloaded < 0) {
            snprintf(msg, msglen, "ifreload failed.\n%s", out);
            return -1;
        }
        rc = bounce_ifup(iface, out, sizeof out);
        snprintf(msg, msglen, "Restarted %s with ifupdown.\n%s", iface, out);
        return rc;
    }
    snprintf(msg, msglen, "No supported network backend found.");
    return -1;
}

static int restart_network(metrics_t *m)
{
    const net_iface_t *n;
    char body[320], result[1600], bin[256];
    int ch;

    metrics_refresh(m);
    n = primary_iface(m);
    if (!n) {
        dialog_key("Restart Management Network",
                   "No active non-loopback interface was found.",
                   "<Esc> Close");
        return 0;
    }
    if (!is_root()) {
        dialog_key("Restart Management Network",
                   "Root privileges are required to restart the network.",
                   "<Esc> Close");
        return 0;
    }
    snprintf(body, sizeof body,
             find_bin("ifreload", bin, sizeof bin)
                 ? "Reload the network configuration?\n\n"
                   "ifreload applies %s without taking a bridge down."
                 : "Restart the management network on %s?\n\n"
                   "The link will drop and come back.",
             n->name);
    ch = dialog_key("Restart Management Network", body, "[Y] Restart    [N] Cancel");
    if (ch == KEY_F(2))
        return ACT_CLOSE;
    if (ch != 'y' && ch != 'Y')
        return 0;
    dialog_flash("Restart Management Network", "Restarting the management network...");
    restart_one(n->name, result, sizeof result);
    metrics_refresh(m);
    dialog_key("Restart Management Network", result, "<Esc> Close");
    return ui_stop ? ACT_STOP : 0;
}

static int ping_once(const char *host)
{
    char ping[256];
    char *argv[7];
    pid_t pid;
    int status;

    if (!valid_ipv4(host) || !find_bin("ping", ping, sizeof ping))
        return -1;
    argv[0] = ping;
    argv[1] = "-c";
    argv[2] = "1";
    argv[3] = "-W";
    argv[4] = "2";
    argv[5] = (char *)host;
    argv[6] = NULL;
    pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        child_exec(argv, devnull, -1);
    }
    if (wait_status(pid, &status) != 0)
        return -1;
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return 1;
    if (WIFEXITED(status) && WEXITSTATUS(status) == 127)
        return -1;
    return 0;
}

static void show_ping_results(const char *const labels[], const int *result, int n)
{
    modal_enter();
    for (;;) {
        int rows, cols, h, w, i, ch;
        WINDOW *win;

        if (ui_stop) {
            modal_leave();
            return;
        }
        getmaxyx(stdscr, rows, cols);
        h = n + 6;
        w = 52;
        if (h > rows - 2)
            h = rows - 2;
        if (w > cols - 2)
            w = cols - 2;
        if (h < 8 || w < 30) {
            if (wait_too_small() == ACT_BACK) {
                modal_leave();
                return;
            }
            continue;
        }
        win = panel_open(h, w, "Test Management Network");
        if (!win) {
            if (wait_too_small() == ACT_BACK) {
                modal_leave();
                return;
            }
            continue;
        }
        for (i = 0; i < n && 3 + i < h - 2; i++) {
            const char *mark = "FAIL";
            int attr = ui_attr_select();
            char line[80];
            if (result[i] == 1) {
                mark = "PASS";
                attr = ui_attr_header();
            } else if (result[i] < 0) {
                mark = "ERROR";
            } else if (result[i] == 2) {
                mark = "SKIP";
                attr = ui_attr_text();
            }
            snprintf(line, sizeof line, "%-28s %s", labels[i], mark);
            panel_row(win, 3 + i, attr, line, 2);
        }
        panel_row(win, h - 2, ui_attr_header(), "<Esc> Close", 2);
        wrefresh(win);
        ch = ui_getch(win);
        panel_close(win);
        if (ch == KEY_RESIZE) {
            draw_backdrop();
            continue;
        }
        modal_leave();
        return;
    }
}

static int local_port_open(int port)
{
    int fd, rc;
    struct sockaddr_in addr;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return 0;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1) {
        close(fd);
        return 0;
    }
    rc = connect(fd, (struct sockaddr *)&addr, sizeof addr);
    close(fd);
    return rc == 0;
}

static void test_network(metrics_t *m)
{
    char ping[256];
    char gwlabel[64];
    const char *labels[4];
    const char *hosts[3];
    int result[4];
    int i, n = 3;

    metrics_refresh(m);
    if (!find_bin("ping", ping, sizeof ping)) {
        dialog_key("Test Management Network",
                   "ping was not found. Install iputils or inetutils.",
                   "<Esc> Close");
        return;
    }
    if (m->gateway[0] && valid_ipv4(m->gateway)) {
        snprintf(gwlabel, sizeof gwlabel, "Gateway %s", m->gateway);
        hosts[0] = m->gateway;
    } else {
        snprintf(gwlabel, sizeof gwlabel, "Gateway (none)");
        hosts[0] = NULL;
    }
    labels[0] = gwlabel;
    labels[1] = "1.1.1.1";
    labels[2] = "8.8.8.8";
    hosts[1] = "1.1.1.1";
    hosts[2] = "8.8.8.8";

    for (i = 0; i < 3; i++) {
        char progress[80];
        if (!hosts[i]) {
            result[i] = 2;
            continue;
        }
        if (ui_stop)
            return;
        snprintf(progress, sizeof progress, "Pinging %s ...", labels[i]);
        dialog_flash("Test Management Network", progress);
        result[i] = ping_once(hosts[i]);
    }
    if (m->proxmox || host_is_proxmox()) {
        labels[n] = "Web UI :8006";
        result[n] = local_port_open(8006) ? 1 : 0;
        n++;
    }
    show_ping_results(labels, result, n);
}

static int ssh_query(char *unit, size_t ulen, char *state, size_t slen)
{
    char ctl[256];
    const char *cands[2] = { "ssh.service", "sshd.service" };
    char active[2][32];
    int loaded[2] = {0, 0};
    int i, choice = -1;

    unit[0] = '\0';
    state[0] = '\0';
    if (!find_bin("systemctl", ctl, sizeof ctl))
        return -1;
    for (i = 0; i < 2; i++) {
        char out[64];
        char *show_argv[] = {
            ctl, "show", "-p", "LoadState", "--value", (char *)cands[i], NULL
        };
        char *act_argv[] = { ctl, "is-active", (char *)cands[i], NULL };
        out[0] = '\0';
        run_capture(show_argv, out, sizeof out);
        trim_inplace(out);
        loaded[i] = strcmp(out, "loaded") == 0;
        out[0] = '\0';
        run_capture(act_argv, out, sizeof out);
        trim_inplace(out);
        metrics_copy(active[i], sizeof active[i], out[0] ? out : "unknown");
    }
    for (i = 0; i < 2; i++) {
        if (loaded[i] && strcmp(active[i], "active") == 0) {
            choice = i;
            break;
        }
    }
    if (choice < 0) {
        for (i = 0; i < 2; i++) {
            if (loaded[i]) {
                choice = i;
                break;
            }
        }
    }
    if (choice < 0)
        return -1;
    metrics_copy(unit, ulen, cands[choice]);
    metrics_copy(state, slen, active[choice]);
    return 0;
}

static void ssh_ctl(const char *unit, int enable)
{
    char ctl[256], out[1024], msg[1200];
    int rc;

    if (!is_root()) {
        dialog_key("Troubleshooting Options",
                   "Root privileges are required to change the SSH service.",
                   "<Esc> Close");
        return;
    }
    if (!unit || !unit[0]) {
        dialog_key("Troubleshooting Options",
                   "No ssh.service or sshd.service unit was found.",
                   "<Esc> Close");
        return;
    }
    if (!find_bin("systemctl", ctl, sizeof ctl)) {
        dialog_key("Troubleshooting Options", "systemctl was not found.", "<Esc> Close");
        return;
    }
    dialog_flash("Troubleshooting Options", enable ? "Enabling SSH..." : "Disabling SSH...");
    {
        char *argv[] = {
            ctl, enable ? "enable" : "disable", "--now", (char *)unit, NULL
        };
        rc = run_capture(argv, out, sizeof out);
    }
    format_cmd_result(rc, out, msg, sizeof msg);
    dialog_key("Troubleshooting Options", msg, "<Esc> Close");
}

static void drop_shell(void)
{
    pid_t pid, old_pgrp;
    int status = 0;
    void (*old_ttou)(int);
    void (*old_ttin)(int);

    def_prog_mode();
    endwin();
    printf("\nlinux-dcui: interactive shell. Type 'exit' to return to the console.\n\n");
    fflush(stdout);

    old_pgrp = tcgetpgrp(STDIN_FILENO);
    old_ttou = signal(SIGTTOU, SIG_IGN);
    old_ttin = signal(SIGTTIN, SIG_IGN);
    pid = fork();
    if (pid < 0) {
        printf("Could not start a shell (%s).\nPress Enter.", strerror(errno));
        fflush(stdout);
        getchar();
    } else if (pid == 0) {
        setpgid(0, 0);
        tcsetpgrp(STDIN_FILENO, getpid());
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGTTOU, SIG_DFL);
        signal(SIGTTIN, SIG_DFL);
        execl("/bin/bash", "bash", "-l", (char *)NULL);
        execl("/bin/sh", "sh", (char *)NULL);
        _exit(127);
    } else {
        setpgid(pid, pid);
        tcsetpgrp(STDIN_FILENO, pid);
        for (;;) {
            pid_t r = waitpid(pid, &status, WUNTRACED);
            if (r == pid) {
                if (WIFSTOPPED(status)) {
                    kill(pid, SIGCONT);
                    continue;
                }
                break;
            }
            if (r < 0 && errno == EINTR) {
                if (ui_stop)
                    kill(pid, SIGHUP);
                continue;
            }
            break;
        }
        if (old_pgrp > 0)
            tcsetpgrp(STDIN_FILENO, old_pgrp);
        if (WIFEXITED(status) && WEXITSTATUS(status) == 127)
            printf("Could not start /bin/bash or /bin/sh.\n");
    }
    signal(SIGTTOU, old_ttou);
    signal(SIGTTIN, old_ttin);
    printf("\nReturning to linux-dcui...\n");
    fflush(stdout);
    reset_prog_mode();
    refresh();
}

static void maybe_shell(void)
{
    const char *body;
    int ch;

    if (is_root())
        body = "Drop to a root shell on this console?\nType exit to return to linux-dcui.";
    else
        body = "Not running as root.\nOpen a shell as the current user?\nType exit to return to linux-dcui.";
    ch = dialog_key("Local Shell", body, "[Y] Open shell    [N] Cancel");
    if (ch == 'y' || ch == 'Y')
        drop_shell();
}

static const char dcui_dropin_dir[] = "/etc/systemd/system/getty@tty1.service.d";
static const char dcui_dropin[] = "/etc/systemd/system/getty@tty1.service.d/override.conf";

static int dcui_startup_enabled(void)
{
    struct stat st;

    if (lstat(dcui_dropin, &st) != 0)
        return 0;
    return S_ISREG(st.st_mode);
}

static int on_tty1(void)
{
    char name[64];

    if (ttyname_r(STDIN_FILENO, name, sizeof name) != 0)
        return 0;
    return strcmp(name, "/dev/tty1") == 0;
}

static int dcui_self_exe(char *out, size_t outlen)
{
    ssize_t n;
    size_t i;

    if (!out || outlen < 2)
        return -1;
    n = readlink("/proc/self/exe", out, outlen - 1);
    if (n < 0 || (size_t)n >= outlen - 1)
        return -1;
    out[n] = '\0';
    if (out[0] != '/')
        return -1;
    for (i = 0; out[i]; i++) {
        unsigned char c = (unsigned char)out[i];
        if (c <= 32 || c == 127 || c == '\'' || c == '"' || c == '\\')
            return -1;
    }
    if (access(out, X_OK) != 0)
        return -1;
    return 0;
}

static int systemctl_reload(void)
{
    char ctl[256], out[256];
    char *argv[3];

    if (!find_bin("systemctl", ctl, sizeof ctl))
        return -1;
    argv[0] = ctl;
    argv[1] = "daemon-reload";
    argv[2] = NULL;
    return run_capture(argv, out, sizeof out) == 0 ? 0 : -1;
}

static int open_login_prompt(void)
{
    char bin[256];
    const char *term;
    void (*old_int)(int);
    void (*old_term)(int);
    void (*old_hup)(int);

    if (!find_bin("agetty", bin, sizeof bin))
        return -1;
    term = getenv("TERM");
    if (!term || !term[0] || strlen(term) > 32)
        term = "linux";
    def_prog_mode();
    endwin();
    old_int = signal(SIGINT, SIG_DFL);
    old_term = signal(SIGTERM, SIG_DFL);
    old_hup = signal(SIGHUP, SIG_DFL);
    execl(bin, "agetty", "-o", "-p -- \\u", "--noclear", "-", term, (char *)NULL);
    signal(SIGINT, old_int);
    signal(SIGTERM, old_term);
    signal(SIGHUP, old_hup);
    reset_prog_mode();
    refresh();
    return -1;
}

static void dcui_startup_set(int enable)
{
    char exe[256], body[640], err[256];
    struct stat st;
    int n;

    if (!is_root()) {
        dialog_key("DCUI at startup",
                   "Root privileges are required to change tty1.",
                   "<Esc> Close");
        return;
    }
    if (access("/etc/systemd/system", W_OK) != 0) {
        dialog_key("DCUI at startup",
                   "This host has no writable systemd system directory.",
                   "<Esc> Close");
        return;
    }
    if (enable) {
        if (dcui_self_exe(exe, sizeof exe) != 0) {
            dialog_key("DCUI at startup",
                       "Cannot use this program path in a systemd unit.",
                       "<Esc> Close");
            return;
        }
        if (lstat(dcui_dropin_dir, &st) != 0) {
            if (mkdir(dcui_dropin_dir, 0755) != 0) {
                snprintf(err, sizeof err, "Cannot create %s: %s", dcui_dropin_dir, strerror(errno));
                dialog_key("DCUI at startup", err, "<Esc> Close");
                return;
            }
        }
        if (lstat(dcui_dropin_dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
            dialog_key("DCUI at startup",
                       "The getty drop-in path is not a directory.",
                       "<Esc> Close");
            return;
        }
        n = snprintf(body, sizeof body,
                     "# Written by linux-dcui. tty1 opens this console after boot.\n"
                     "[Service]\n"
                     "ExecStart=\n"
                     "ExecStart=-%s\n"
                     "Restart=always\n"
                     "RestartSec=1\n"
                     "StandardInput=tty\n"
                     "StandardOutput=tty\n"
                     "TTYReset=yes\n"
                     "TTYVHangup=yes\n",
                     exe);
        if (n < 0 || (size_t)n >= sizeof body) {
            dialog_key("DCUI at startup", "The unit file would be too long.", "<Esc> Close");
            return;
        }
        if (write_private_file(dcui_dropin, body, err, sizeof err) != 0) {
            dialog_key("DCUI at startup", err, "<Esc> Close");
            return;
        }
        if (systemctl_reload() != 0)
            dialog_key("DCUI at startup",
                       "Saved. systemctl daemon-reload failed.\n"
                       "tty1 still opens linux-dcui on the next reboot.\n"
                       "Exit on that console opens a login prompt.",
                       "<Esc> Close");
        else
            dialog_key("DCUI at startup",
                       "tty1 will open linux-dcui on the next reboot.\n"
                       "Exit on that console opens a login prompt.\n"
                       "Logging out of that prompt brings the console back.",
                       "<Esc> Close");
        return;
    }

    if (lstat(dcui_dropin, &st) == 0 && S_ISLNK(st.st_mode)) {
        dialog_key("DCUI at startup", "Refusing to remove a symlink.", "<Esc> Close");
        return;
    }
    if (unlink(dcui_dropin) != 0 && errno != ENOENT) {
        snprintf(err, sizeof err, "Cannot remove %s: %s", dcui_dropin, strerror(errno));
        dialog_key("DCUI at startup", err, "<Esc> Close");
        return;
    }
    rmdir(dcui_dropin_dir);
    if (systemctl_reload() != 0)
        dialog_key("DCUI at startup",
                   "Removed. systemctl daemon-reload failed.\n"
                   "tty1 still returns to the login prompt on the next reboot.",
                   "<Esc> Close");
    else
        dialog_key("DCUI at startup",
                   "tty1 will show the login prompt after the next reboot.",
                   "<Esc> Close");
}

static int troubleshoot(void)
{
    for (;;) {
        const char *items[4];
        char unit[64], state[32], subtitle[160];
        int sel = 0, rc, ch, startup;

        if (ui_stop)
            return ACT_STOP;
        startup = dcui_startup_enabled();
        items[0] = "Enable and start SSH";
        items[1] = "Disable and stop SSH";
        items[2] = startup ? "Disable DCUI at startup" : "Enable DCUI at startup";
        items[3] = "Exit linux-dcui";
        if (ssh_query(unit, sizeof unit, state, sizeof state) == 0)
            snprintf(subtitle, sizeof subtitle, "SSH %s: %s", unit, state);
        else
            snprintf(subtitle, sizeof subtitle, "SSH service: not found");
        rc = menu_choose("Troubleshooting Options", subtitle, items, 4, &sel);
        if (rc < 0)
            return rc;
        if (rc == 0)
            ssh_ctl(unit, 1);
        else if (rc == 1)
            ssh_ctl(unit, 0);
        else if (rc == 2) {
            ch = dialog_key("DCUI at startup",
                            startup
                                ? "Restore the login prompt on tty1 at the next reboot?"
                                : "Open linux-dcui on tty1 after the next reboot?\n"
                                  "Keep SSH or Ctrl+Alt+F2 available.",
                            startup ? "[Y] Disable    [N] Cancel" : "[Y] Enable    [N] Cancel");
            if (ch == 'y' || ch == 'Y')
                dcui_startup_set(!startup);
        } else {
            ch = dialog_key("Exit",
                            (startup && on_tty1())
                                ? "Leave linux-dcui and open a login prompt?"
                                : "Leave linux-dcui and return to the shell?",
                            "[Y] Exit    [N] Cancel");
            if (ch == 'y' || ch == 'Y') {
                if (startup && on_tty1()) {
                    if (open_login_prompt() != 0)
                        dialog_key("Exit", "Could not open a login prompt.", "<Esc> Close");
                } else {
                    return ACT_EXIT;
                }
            }
        }
    }
}

static int read_file_tail(const char *path, char *buf, size_t buflen)
{
    FILE *f;
    long sz, start;

    if (!buf || buflen < 2)
        return -1;
    buf[0] = '\0';
    f = fopen(path, "r");
    if (!f)
        return -1;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return -1;
    }
    sz = ftell(f);
    if (sz < 0) {
        fclose(f);
        return -1;
    }
    start = 0;
    if ((size_t)sz + 1 > buflen)
        start = sz - (long)(buflen - 1);
    if (fseek(f, start, SEEK_SET) != 0) {
        fclose(f);
        return -1;
    }
    if (start > 0) {
        int c;
        while ((c = fgetc(f)) != EOF && c != '\n')
            ;
    }
    {
        size_t n = fread(buf, 1, buflen - 1, f);
        buf[n] = '\0';
    }
    fclose(f);
    return buf[0] ? 0 : -1;
}

static void push_log(char lines[][LOG_W], int *count, int *next, const char *s, size_t len)
{
    size_t i, n = len;
    char *dst = lines[*next];

    if (n >= LOG_W)
        n = LOG_W - 1;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\t' || c < 32 || c == 127)
            dst[i] = ' ';
        else
            dst[i] = (char)c;
    }
    dst[n] = '\0';
    *next = (*next + 1) % LOG_MAX;
    if (*count < LOG_MAX)
        (*count)++;
}

static void order_logs(char lines[][LOG_W], int count, int next)
{
    char tmp[LOG_W];
    int shift, i;

    if (count < LOG_MAX || next == 0)
        return;
    shift = next;
    while (shift-- > 0) {
        memcpy(tmp, lines[0], LOG_W);
        for (i = 0; i < LOG_MAX - 1; i++)
            memcpy(lines[i], lines[i + 1], LOG_W);
        memcpy(lines[LOG_MAX - 1], tmp, LOG_W);
    }
}

static int collect_lines(const char *text, char lines[][LOG_W])
{
    const char *p = text ? text : "";
    int count = 0, next = 0;

    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len && p[len - 1] == '\r')
            len--;
        if (len > 0)
            push_log(lines, &count, &next, p, len);
        if (!nl)
            break;
        p = nl + 1;
    }
    order_logs(lines, count, next);
    return count;
}

static int load_logs(char *buf, size_t buflen, char *source, size_t srclen)
{
    char bin[256];

    buf[0] = '\0';
    if (find_bin("journalctl", bin, sizeof bin)) {
        char *argv[] = { bin, "-n", "100", "--no-pager", "-o", "short", NULL };
        int rc = run_capture(argv, buf, buflen);
        if (rc == 0 && buf[0]) {
            metrics_copy(source, srclen, "journalctl -n 100");
            return 0;
        }
    }
    if (read_file_tail("/var/log/syslog", buf, buflen) == 0) {
        metrics_copy(source, srclen, "/var/log/syslog");
        return 0;
    }
    if (read_file_tail("/var/log/messages", buf, buflen) == 0) {
        metrics_copy(source, srclen, "/var/log/messages");
        return 0;
    }
    metrics_copy(source, srclen, "no log source");
    buf[0] = '\0';
    return -1;
}

static int view_logs(void)
{
    char *buf;
    char (*lines)[LOG_W];
    char source[64];
    int count = 0, top = 0;

    buf = malloc(131072);
    lines = calloc(LOG_MAX, LOG_W);
    if (!buf || !lines) {
        free(buf);
        free(lines);
        dialog_key("System Logs", "Not enough memory to read logs.", "<Esc> Close");
        return 0;
    }
    load_logs(buf, 131072, source, sizeof source);
    count = collect_lines(buf, lines);
    free(buf);
    buf = NULL;

    modal_enter();
    for (;;) {
        int rows, cols, h, w, vis, i, ch, shown;
        char footer[160];
        WINDOW *win;

        if (ui_stop)
            break;
        getmaxyx(stdscr, rows, cols);
        h = rows - 2;
        w = cols - 4;
        if (w > 110)
            w = 110;
        if (h < 8 || w < 30) {
            if (wait_too_small() == ACT_BACK)
                break;
            continue;
        }
        win = panel_open(h, w, "System Logs");
        if (!win) {
            if (wait_too_small() == ACT_BACK)
                break;
            continue;
        }
        panel_row(win, 2, ui_attr_header(), source, 2);
        vis = h - 5;
        if (vis < 1)
            vis = 1;
        if (count <= vis)
            top = 0;
        else if (top > count - vis)
            top = count - vis;
        if (top < 0)
            top = 0;
        shown = 0;
        if (count == 0) {
            panel_row(win, 4, ui_attr_text(), "(no log lines)", 2);
        } else {
            for (i = 0; i < vis && top + i < count; i++) {
                panel_row(win, 3 + i, ui_attr_text(), lines[top + i], 2);
                shown++;
            }
        }
        snprintf(footer, sizeof footer, "%s   %d-%d of %d    <Up/Down> <PgUp/PgDn> <Esc>",
                 source, count ? top + 1 : 0, count ? top + shown : 0, count);
        panel_row(win, h - 2, ui_attr_header(), footer, 2);
        wrefresh(win);
        ch = ui_getch(win);
        panel_close(win);
        if (ch == KEY_RESIZE) {
            draw_backdrop();
            continue;
        }
        if (ui_stop) {
            free(lines);
            modal_leave();
            return ACT_STOP;
        }
        if (ch == KEY_F(2)) {
            free(lines);
            modal_leave();
            return ACT_CLOSE;
        }
        if (ch == 27 || ch == 'q' || ch == 'Q')
            break;
        if (ch == KEY_UP || ch == 'k') {
            if (top > 0)
                top--;
        } else if (ch == KEY_DOWN || ch == 'j') {
            if (top + vis < count)
                top++;
        } else if (ch == KEY_PPAGE) {
            top -= vis;
            if (top < 0)
                top = 0;
        } else if (ch == KEY_NPAGE) {
            top += vis;
            if (count > vis && top > count - vis)
                top = count - vis;
        } else if (ch == KEY_HOME) {
            top = 0;
        } else if (ch == KEY_END) {
            top = (count > vis) ? count - vis : 0;
        }
    }
    free(lines);
    modal_leave();
    return 0;
}

static int do_power(const char *verb, const char *progress)
{
    char bin[256], out[1024], msg[1200];
    int rc;

    if (!is_root()) {
        dialog_key("Power Options",
                   "Root privileges are required to reboot or shut down.",
                   "<Esc> Close");
        return -1;
    }
    dialog_flash("Power Options", progress);
    if (find_bin("systemctl", bin, sizeof bin)) {
        char *argv[] = { bin, (char *)verb, NULL };
        rc = run_capture(argv, out, sizeof out);
    } else if (find_bin(verb, bin, sizeof bin)) {
        char *argv[] = { bin, NULL };
        rc = run_capture(argv, out, sizeof out);
    } else {
        dialog_key("Power Options", "systemctl was not found.", "<Esc> Close");
        return -1;
    }
    if (rc == 0) {
        dialog_flash("Power Options", progress);
        sleep(120);
        return 0;
    }
    format_cmd_result(rc, out, msg, sizeof msg);
    dialog_key("Power Options", msg, "<Esc> Close");
    return -1;
}

struct auth_secret {
    const char *user;
    const char *pass;
};

static int auth_conv(int n, const struct pam_message **msg,
                     struct pam_response **resp, void *data)
{
    const struct auth_secret *secret = data;
    struct pam_response *out;
    int i;

    if (n <= 0 || n > 16 || !resp)
        return PAM_CONV_ERR;
    out = calloc((size_t)n, sizeof *out);
    if (!out)
        return PAM_CONV_ERR;
    for (i = 0; i < n; i++) {
        const char *src = "";
        int style;

        if (!msg || !msg[i]) {
            while (i-- > 0)
                free(out[i].resp);
            free(out);
            return PAM_CONV_ERR;
        }
        style = msg[i]->msg_style;
        if (style == PAM_PROMPT_ECHO_OFF)
            src = secret->pass ? secret->pass : "";
        else if (style == PAM_PROMPT_ECHO_ON)
            src = secret->user ? secret->user : "";
        out[i].resp = strdup(src);
        if (!out[i].resp) {
            while (i-- > 0)
                free(out[i].resp);
            free(out);
            return PAM_CONV_ERR;
        }
    }
    *resp = out;
    return PAM_SUCCESS;
}

static int valid_login_name(const char *s)
{
    size_t i, n;

    if (!s)
        return 0;
    n = strlen(s);
    if (n < 1 || n > 32)
        return 0;
    if (s[0] == '-' || s[0] == '.')
        return 0;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!isalnum(c) && c != '_' && c != '-' && c != '.')
            return 0;
    }
    return 1;
}

static int user_may_admin(const char *name)
{
    struct passwd *pw;
    gid_t stack[64];
    gid_t *groups = stack;
    int ng = 64, i, owned = 0, ok = 0;

    pw = getpwnam(name);
    if (!pw)
        return 0;
    if (pw->pw_uid == 0)
        return 1;
    if (getgrouplist(name, pw->pw_gid, groups, &ng) < 0) {
        if (ng <= 0 || ng > 256)
            return 0;
        groups = calloc((size_t)ng, sizeof *groups);
        if (!groups)
            return 0;
        owned = 1;
        if (getgrouplist(name, pw->pw_gid, groups, &ng) < 0) {
            free(groups);
            return 0;
        }
    }
    for (i = 0; i < ng; i++) {
        struct group *gr = getgrgid(groups[i]);
        if (gr && gr->gr_name &&
            (strcmp(gr->gr_name, "sudo") == 0 || strcmp(gr->gr_name, "wheel") == 0)) {
            ok = 1;
            break;
        }
    }
    if (owned)
        free(groups);
    return ok;
}

static int pam_login(const char *user, const char *pass)
{
    struct auth_secret secret;
    struct pam_conv conv;
    pam_handle_t *pamh = NULL;
    int rc;

    secret.user = user;
    secret.pass = pass;
    conv.conv = auth_conv;
    conv.appdata_ptr = &secret;
    rc = pam_start("linux-dcui", user, &conv, &pamh);
    if (rc != PAM_SUCCESS)
        return -2;
    rc = pam_authenticate(pamh, 0);
    if (rc == PAM_SUCCESS)
        rc = pam_acct_mgmt(pamh, 0);
    pam_end(pamh, rc);
    if (rc != PAM_SUCCESS)
        return -1;
    return user_may_admin(user) ? 0 : -1;
}

static int name_char(int ch)
{
    unsigned char c = (unsigned char)ch;
    return isalnum(c) || c == '_' || c == '-' || c == '.';
}

static void auth_edit(char *s, size_t cap, int *cur, int ch, int allow_any)
{
    if (ch == KEY_BACKSPACE || ch == 127 || ch == 8) {
        field_backspace(s, cur);
        return;
    }
    if (ch == KEY_DC) {
        field_delete(s, cur);
        return;
    }
    if (ch == KEY_LEFT) {
        if (*cur > 0)
            (*cur)--;
        return;
    }
    if (ch == KEY_RIGHT) {
        if (*cur < (int)strlen(s))
            (*cur)++;
        return;
    }
    if (ch == KEY_HOME) {
        *cur = 0;
        return;
    }
    if (ch == KEY_END) {
        *cur = (int)strlen(s);
        return;
    }
    if (ch >= 32 && ch < 127 && (allow_any || name_char(ch)))
        field_insert(s, cap, cur, (char)ch);
}

static void auth_field_view(const char *s, int cur, int width, int mask,
                            char *out, int *view_cur)
{
    int n = s ? (int)strlen(s) : 0;
    int start = 0, i;

    if (cur < 0)
        cur = 0;
    if (cur > n)
        cur = n;
    if (cur >= width)
        start = cur - (width - 1);
    for (i = 0; i < width && start + i < n; i++)
        out[i] = mask ? '*' : s[start + i];
    out[i] = '\0';
    *view_cur = cur - start;
}

static int auth_paint_field(WINDOW *w, int y, int x, int width,
                            const char *s, int cur, int mask, int active)
{
    char shown[80];
    int view_cur = 0, i, n;

    if (width > (int)sizeof shown - 1)
        width = (int)sizeof shown - 1;
    if (width < 1)
        width = 1;
    auth_field_view(s, cur, width, mask, shown, &view_cur);
    wattrset(w, active ? ui_attr_select() : ui_attr_text());
    mvwhline(w, y, x, ' ', width);
    n = (int)strlen(shown);
    for (i = 0; i < n; i++)
        mvwaddch(w, y, x + i, (unsigned char)shown[i]);
    return view_cur;
}

int actions_authenticate(void)
{
    char user[33];
    char pass[65];
    int user_cur, pass_cur, field, result = -1;

    metrics_copy(user, sizeof user, "root");
    pass[0] = '\0';
    user_cur = (int)strlen(user);
    pass_cur = 0;
    field = 1;

    modal_enter();
    for (;;) {
        WINDOW *win;
        int rows, cols, h = 12, w = 62, ch, fx = 16, fw, view_cur;

        if (ui_stop)
            break;
        getmaxyx(stdscr, rows, cols);
        if (h > rows - 2)
            h = rows - 2;
        if (w > cols - 2)
            w = cols - 2;
        if (h < 12 || w < 40) {
            if (wait_too_small() == ACT_BACK)
                break;
            continue;
        }
        win = panel_open(h, w, "Authentication Required");
        if (!win) {
            if (wait_too_small() == ACT_BACK)
                break;
            continue;
        }
        fw = w - fx - 3;
        if (fw > 32)
            fw = 32;
        if (fw < 8)
            fw = 8;
        panel_row(win, 3, ui_attr_text(), "Login Name:", 2);
        panel_row(win, 5, ui_attr_text(), "Password:", 2);
        view_cur = auth_paint_field(win, 3, fx, fw, user, user_cur, 0, field == 0);
        if (field == 1)
            view_cur = auth_paint_field(win, 5, fx, fw, pass, pass_cur, 1, 1);
        else
            auth_paint_field(win, 5, fx, fw, pass, pass_cur, 1, 0);
        panel_row(win, 8, ui_attr_header(), "<Enter> OK    <Esc> Cancel", 2);
        panel_row(win, h - 2, ui_attr_bar(), "<Enter> OK    <Esc> Cancel", 2);
        curs_set(1);
        wmove(win, field == 0 ? 3 : 5, fx + view_cur);
        wrefresh(win);
        ch = ui_getch(win);
        panel_close(win);
        if (ch == KEY_RESIZE) {
            draw_backdrop();
            continue;
        }
        if (ui_stop)
            break;
        if (ch == 27) {
            break;
        }
        if (ch == '\t' || ch == KEY_BTAB || ch == KEY_UP || ch == KEY_DOWN) {
            field = field ? 0 : 1;
            continue;
        }
        if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
            int st = -1;
            if (valid_login_name(user) && pass[0] != '\0')
                st = pam_login(user, pass);
            explicit_bzero(pass, sizeof pass);
            pass_cur = 0;
            if (st == 0) {
                result = 0;
                break;
            }
            if (st == -2)
                dialog_key("Authentication Required",
                           "The PAM service linux-dcui is not installed.",
                           "<Enter> OK");
            else
                dialog_key("Authentication Required",
                           "Authentication failed.\n\nInvalid login or password.",
                           "<Enter> OK");
            field = 1;
            continue;
        }
        if (field == 0)
            auth_edit(user, sizeof user, &user_cur, ch, 0);
        else
            auth_edit(pass, sizeof pass, &pass_cur, ch, 1);
    }
    explicit_bzero(pass, sizeof pass);
    curs_set(0);
    modal_leave();
    return result;
}

static int valid_hostname(const char *s)
{
    size_t i, n, label = 0;

    if (!s)
        return 0;
    n = strlen(s);
    if (n < 1 || n > 64)
        return 0;
    if (s[0] == '.' || s[n - 1] == '.' || s[0] == '-' || s[n - 1] == '-')
        return 0;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '.') {
            if (label == 0 || s[i - 1] == '-')
                return 0;
            label = 0;
            continue;
        }
        if (!isalnum(c) && c != '-')
            return 0;
        if (label == 0 && c == '-')
            return 0;
        if (++label > 63)
            return 0;
    }
    return 1;
}

static void host_short(const char *fqdn, char *out, size_t outlen)
{
    const char *dot = strchr(fqdn ? fqdn : "", '.');
    size_t n = dot ? (size_t)(dot - fqdn) : strlen(fqdn ? fqdn : "");

    if (outlen == 0)
        return;
    if (n >= outlen)
        n = outlen - 1;
    memcpy(out, fqdn, n);
    out[n] = '\0';
}

static int name_token(const char *tok, const char *a, const char *b,
                      const char *c, const char *d)
{
    if (!tok || !tok[0])
        return 0;
    if (a && a[0] && strcmp(tok, a) == 0)
        return 1;
    if (b && b[0] && strcmp(tok, b) == 0)
        return 1;
    if (c && c[0] && strcmp(tok, c) == 0)
        return 1;
    if (d && d[0] && strcmp(tok, d) == 0)
        return 1;
    return 0;
}

static int update_hosts(const char *ip, const char *fqdn, const char *old,
                        char *err, size_t errlen)
{
    const char *path = "/etc/hosts";
    const char *tmp = "/etc/hosts.dcui.tmp";
    const char *backup = "/etc/hosts.dcui.bak";
    char sold[64], snew[64], line[1024];
    FILE *in, *out;
    struct stat st;
    int fd;

    host_short(old ? old : "", sold, sizeof sold);
    host_short(fqdn, snew, sizeof snew);
    if (lstat(path, &st) == 0 && S_ISLNK(st.st_mode)) {
        snprintf(err, errlen, "Refusing to replace symlink %s.", path);
        return -1;
    }
    in = fopen(path, "r");
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
    if (fd < 0) {
        if (in)
            fclose(in);
        snprintf(err, errlen, "Cannot write %s: %s", tmp, strerror(errno));
        return -1;
    }
    out = fdopen(fd, "w");
    if (!out) {
        if (in)
            fclose(in);
        close(fd);
        unlink(tmp);
        snprintf(err, errlen, "Cannot open temporary hosts file.");
        return -1;
    }
    if (in) {
        while (fgets(line, sizeof line, in)) {
            char copy[1024];
            char *tok, *save = NULL;
            int drop = 0;
            size_t n = strlen(line);

            if (n && line[n - 1] != '\n' && !feof(in)) {
                if (fputs(line, out) < 0) {
                    snprintf(err, errlen, "Write failed while editing hosts.");
                    goto hosts_fail;
                }
                continue;
            }
            metrics_copy(copy, sizeof copy, line);
            if (n && copy[n - 1] == '\n')
                copy[n - 1] = '\0';
            if (n > 1 && copy[strlen(copy) - 1] == '\r')
                copy[strlen(copy) - 1] = '\0';
            if (copy[0] != '#') {
                for (tok = strtok_r(copy, " \t", &save); tok;
                     tok = strtok_r(NULL, " \t", &save)) {
                    if (strcmp(tok, "localhost") == 0)
                        continue;
                    if (name_token(tok, fqdn, snew, old, sold)) {
                        drop = 1;
                        break;
                    }
                }
            }
            if (!drop && fputs(line, out) < 0) {
                snprintf(err, errlen, "Write failed while editing hosts.");
                goto hosts_fail;
            }
        }
        fclose(in);
        in = NULL;
    } else if (fprintf(out, "127.0.0.1 localhost\n::1 localhost ip6-localhost ip6-loopback\n") < 0) {
        snprintf(err, errlen, "Write failed while editing hosts.");
        goto hosts_fail;
    }
    if (strcmp(fqdn, snew) == 0) {
        if (fprintf(out, "%s %s\n", ip, fqdn) < 0) {
            snprintf(err, errlen, "Write failed while editing hosts.");
            goto hosts_fail;
        }
    } else if (fprintf(out, "%s %s %s\n", ip, fqdn, snew) < 0) {
        snprintf(err, errlen, "Write failed while editing hosts.");
        goto hosts_fail;
    }
    if (fflush(out) != 0 || fsync(fileno(out)) != 0) {
        snprintf(err, errlen, "Could not flush %s.", tmp);
        goto hosts_fail;
    }
    if (fclose(out) != 0) {
        out = NULL;
        unlink(tmp);
        snprintf(err, errlen, "Could not close %s.", tmp);
        return -1;
    }
    out = NULL;
    if (lstat(path, &st) == 0) {
        if (copy_regular(path, backup, err, errlen) != 0) {
            unlink(tmp);
            return -1;
        }
    }
    if (rename(tmp, path) != 0) {
        snprintf(err, errlen, "Cannot replace %s: %s", path, strerror(errno));
        unlink(tmp);
        return -1;
    }
    snprintf(err, errlen, "Mapped %s to %s in /etc/hosts.", fqdn, ip);
    return 0;

hosts_fail:
    if (in)
        fclose(in);
    if (out)
        fclose(out);
    unlink(tmp);
    return -1;
}

static int configure_hostname(metrics_t *m)
{
    char name[65], old[65], body[512];
    int cur, ch;
    FILE *hf;

    name[0] = '\0';
    hf = fopen("/etc/hostname", "r");
    if (hf) {
        if (fgets(name, sizeof name, hf)) {
            size_t n = strlen(name);
            if (n && name[n - 1] == '\n')
                name[n - 1] = '\0';
            if (n > 1 && name[strlen(name) - 1] == '\r')
                name[strlen(name) - 1] = '\0';
        }
        fclose(hf);
    }
    if (!name[0])
        metrics_copy(name, sizeof name, m->hostname);
    metrics_copy(old, sizeof old, name);
    cur = (int)strlen(name);

    modal_enter();
    for (;;) {
        WINDOW *win;
        int rows, cols, h = 12, w = 64, view = 0;

        if (ui_stop) {
            modal_leave();
            return ACT_STOP;
        }
        getmaxyx(stdscr, rows, cols);
        if (h > rows - 2)
            h = rows - 2;
        if (w > cols - 2)
            w = cols - 2;
        if (h < 12 || w < 40) {
            if (wait_too_small() == ACT_BACK) {
                modal_leave();
                return ACT_BACK;
            }
            continue;
        }
        win = panel_open(h, w, "Configure Hostname");
        if (!win) {
            if (wait_too_small() == ACT_BACK) {
                modal_leave();
                return ACT_BACK;
            }
            continue;
        }
        panel_row(win, 3, ui_attr_header(),
                  host_is_proxmox() ? "Use a fully qualified name, such as host.example.com."
                                    : "This name is written to /etc/hostname.",
                  2);
        panel_row(win, 5, ui_attr_text(), "Hostname:", 2);
        view = auth_paint_field(win, 5, 14, w - 18, name, cur, 0, 1);
        panel_row(win, h - 2, ui_attr_bar(), "<Enter> Apply    <Esc> Cancel", 2);
        curs_set(1);
        wmove(win, 5, 14 + view);
        wrefresh(win);
        ch = ui_getch(win);
        panel_close(win);
        if (ch == KEY_RESIZE) {
            draw_backdrop();
            continue;
        }
        if (ui_stop) {
            modal_leave();
            return ACT_STOP;
        }
        if (ch == 27 || ch == KEY_F(2)) {
            modal_leave();
            return (ch == KEY_F(2)) ? ACT_CLOSE : ACT_BACK;
        }
        if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
            const net_iface_t *nic;
            char err[256], filebody[80], msg[400];
            int yes;

            if (!valid_hostname(name)) {
                dialog_key("Configure Hostname",
                           "Use 1 to 64 letters, digits, dots, and hyphens.\n"
                           "Labels cannot start or end with a hyphen.",
                           "<Enter> OK");
                continue;
            }
            if (host_is_proxmox() && !strchr(name, '.')) {
                yes = dialog_key("Configure Hostname",
                                 "Proxmox expects a fully qualified name, such as host.example.com.\n\n"
                                 "Apply this single-label name anyway?",
                                 "[Y] Apply    [N] Back");
                if (yes == KEY_F(2)) {
                    modal_leave();
                    return ACT_CLOSE;
                }
                if (yes != 'y' && yes != 'Y')
                    continue;
            }
            if (host_clustered()) {
                yes = dialog_key("Configure Hostname",
                                 "This host is in a Proxmox cluster.\n\n"
                                 "Changing the hostname after the cluster is created is unsupported.",
                                 "[Y] Apply    [N] Cancel");
                if (yes == KEY_F(2)) {
                    modal_leave();
                    return ACT_CLOSE;
                }
                if (yes != 'y' && yes != 'Y')
                    continue;
            } else {
                snprintf(body, sizeof body, "Set the hostname to %s?", name);
                yes = dialog_key("Configure Hostname", body, "[Y] Apply    [N] Back");
                if (yes == KEY_F(2)) {
                    modal_leave();
                    return ACT_CLOSE;
                }
                if (yes != 'y' && yes != 'Y')
                    continue;
            }
            if (!is_root()) {
                dialog_key("Configure Hostname",
                           "Root privileges are required to change the hostname.",
                           "<Esc> Close");
                continue;
            }
            metrics_refresh(m);
            nic = primary_iface(m);
            if (!nic || !valid_ipv4(nic->ipv4)) {
                dialog_key("Configure Hostname",
                           "No management IPv4 address is configured, so /etc/hosts was not changed.",
                           "<Enter> OK");
            } else if (update_hosts(nic->ipv4, name, old, err, sizeof err) != 0) {
                dialog_key("Configure Hostname", err, "<Esc> Close");
                continue;
            }
            snprintf(filebody, sizeof filebody, "%s\n", name);
            if (write_private_file("/etc/hostname", filebody, err, sizeof err) != 0) {
                dialog_key("Configure Hostname", err, "<Esc> Close");
                continue;
            }
            if (sethostname(name, strlen(name)) != 0)
                snprintf(msg, sizeof msg,
                         "Wrote /etc/hostname, but the running name was not changed: %s",
                         strerror(errno));
            else
                snprintf(msg, sizeof msg, "Hostname is now %s.", name);
            metrics_refresh(m);
            dialog_key("Configure Hostname", msg, "<Esc> Close");
            modal_leave();
            return ui_stop ? ACT_STOP : 0;
        }
        auth_edit(name, sizeof name, &cur, ch, 0);
    }
}

static int set_root_password(const char *pass, char *msg, size_t msglen)
{
    char bin[256], line[160];
    int fds[2], status;
    pid_t pid;
    size_t len, off = 0;

    if (!find_bin("chpasswd", bin, sizeof bin)) {
        snprintf(msg, msglen, "chpasswd was not found.");
        return -1;
    }
    len = (size_t)snprintf(line, sizeof line, "root:%s\n", pass);
    if (len >= sizeof line) {
        snprintf(msg, msglen, "Password is too long.");
        return -1;
    }
    if (pipe(fds) != 0) {
        explicit_bzero(line, sizeof line);
        snprintf(msg, msglen, "Could not create a pipe: %s", strerror(errno));
        return -1;
    }
    pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        explicit_bzero(line, sizeof line);
        snprintf(msg, msglen, "Could not start chpasswd: %s", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        int devnull;
        char *argv[2];
        dup2(fds[0], STDIN_FILENO);
        close(fds[0]);
        close(fds[1]);
        devnull = open("/dev/null", O_WRONLY);
        argv[0] = bin;
        argv[1] = NULL;
        child_exec(argv, devnull, -1);
    }
    close(fds[0]);
    while (off < len) {
        ssize_t n = write(fds[1], line + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        off += (size_t)n;
    }
    close(fds[1]);
    explicit_bzero(line, sizeof line);
    if (wait_status(pid, &status) != 0) {
        snprintf(msg, msglen, "chpasswd did not finish.");
        return -1;
    }
    if (exit_code(status) != 0) {
        snprintf(msg, msglen, "chpasswd exited with status %d.", exit_code(status));
        return -1;
    }
    snprintf(msg, msglen, "The root password was changed.");
    return 0;
}

static int configure_root_password(void)
{
    char pass[129], again[129], msg[200];
    int cur = 0, again_cur = 0, field = 0;

    pass[0] = again[0] = '\0';
    modal_enter();
    for (;;) {
        WINDOW *win;
        int rows, cols, h = 13, w = 64, ch, view = 0;

        if (ui_stop) {
            explicit_bzero(pass, sizeof pass);
            explicit_bzero(again, sizeof again);
            modal_leave();
            return ACT_STOP;
        }
        getmaxyx(stdscr, rows, cols);
        if (h > rows - 2)
            h = rows - 2;
        if (w > cols - 2)
            w = cols - 2;
        if (h < 12 || w < 40) {
            if (wait_too_small() == ACT_BACK) {
                explicit_bzero(pass, sizeof pass);
                explicit_bzero(again, sizeof again);
                modal_leave();
                return ACT_BACK;
            }
            continue;
        }
        win = panel_open(h, w, "Configure Root Password");
        if (!win) {
            if (wait_too_small() == ACT_BACK) {
                explicit_bzero(pass, sizeof pass);
                explicit_bzero(again, sizeof again);
                modal_leave();
                return ACT_BACK;
            }
            continue;
        }
        panel_row(win, 3, ui_attr_header(), "This is the root account used by the web UI and SSH.", 2);
        panel_row(win, 5, ui_attr_text(), "New:", 2);
        panel_row(win, 7, ui_attr_text(), "Confirm:", 2);
        view = auth_paint_field(win, 5, 14, w - 18, pass, cur, 1, field == 0);
        if (field == 1)
            view = auth_paint_field(win, 7, 14, w - 18, again, again_cur, 1, 1);
        else
            auth_paint_field(win, 7, 14, w - 18, again, again_cur, 1, 0);
        panel_row(win, h - 2, ui_attr_bar(), "<Enter> Apply    <Esc> Cancel", 2);
        curs_set(1);
        wmove(win, field == 0 ? 5 : 7, 14 + view);
        wrefresh(win);
        ch = ui_getch(win);
        panel_close(win);
        if (ch == KEY_RESIZE) {
            draw_backdrop();
            continue;
        }
        if (ui_stop) {
            explicit_bzero(pass, sizeof pass);
            explicit_bzero(again, sizeof again);
            modal_leave();
            return ACT_STOP;
        }
        if (ch == 27 || ch == KEY_F(2)) {
            explicit_bzero(pass, sizeof pass);
            explicit_bzero(again, sizeof again);
            modal_leave();
            return (ch == KEY_F(2)) ? ACT_CLOSE : ACT_BACK;
        }
        if (ch == '\t' || ch == KEY_BTAB || ch == KEY_UP || ch == KEY_DOWN) {
            field = field ? 0 : 1;
            continue;
        }
        if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
            int yes;
            if (strlen(pass) < 8) {
                dialog_key("Configure Root Password",
                           "Use at least 8 characters.",
                           "<Enter> OK");
                continue;
            }
            if (strcmp(pass, again) != 0) {
                explicit_bzero(again, sizeof again);
                again_cur = 0;
                field = 1;
                dialog_key("Configure Root Password",
                           "The two entries do not match.",
                           "<Enter> OK");
                continue;
            }
            yes = dialog_key("Configure Root Password",
                             "Change the root password now?",
                             "[Y] Apply    [N] Back");
            if (yes == KEY_F(2)) {
                explicit_bzero(pass, sizeof pass);
                explicit_bzero(again, sizeof again);
                modal_leave();
                return ACT_CLOSE;
            }
            if (yes != 'y' && yes != 'Y')
                continue;
            if (!is_root()) {
                dialog_key("Configure Root Password",
                           "Root privileges are required to change the root password.",
                           "<Esc> Close");
                continue;
            }
            set_root_password(pass, msg, sizeof msg);
            explicit_bzero(pass, sizeof pass);
            explicit_bzero(again, sizeof again);
            dialog_key("Configure Root Password", msg, "<Esc> Close");
            modal_leave();
            return ui_stop ? ACT_STOP : 0;
        }
        if (field == 0)
            auth_edit(pass, sizeof pass, &cur, ch, 1);
        else
            auth_edit(again, sizeof again, &again_cur, ch, 1);
    }
}

static int unit_loaded(const char *unit)
{
    char ctl[256], out[64];
    char *argv[7];

    if (!find_bin("systemctl", ctl, sizeof ctl))
        return 0;
    argv[0] = ctl;
    argv[1] = "show";
    argv[2] = "-p";
    argv[3] = "LoadState";
    argv[4] = "--value";
    argv[5] = (char *)unit;
    argv[6] = NULL;
    if (run_capture(argv, out, sizeof out) != 0)
        return 0;
    trim_inplace(out);
    return out[0] != '\0' && strcmp(out, "not-found") != 0;
}

static int restart_services(void)
{
    char ctl[256], out[1200], msg[1400];
    char *argv[6];
    int n = 0, rc, ch;
    const char *body;

    body = host_is_proxmox()
               ? "Restart pveproxy, pvedaemon, and pvestatd?\n\n"
                 "This reloads the web UI and API. Guest machines keep running."
               : "Restart Proxmox management services if this host has them?\n\n"
                 "On a normal Linux system this does nothing when those units are absent.";
    ch = dialog_key("Restart Management Services", body, "[Y] Restart    [N] Cancel");
    if (ch == KEY_F(2))
        return ACT_CLOSE;
    if (ch != 'y' && ch != 'Y')
        return 0;
    if (!is_root()) {
        dialog_key("Restart Management Services",
                   "Root privileges are required to restart services.",
                   "<Esc> Close");
        return 0;
    }
    if (!find_bin("systemctl", ctl, sizeof ctl)) {
        dialog_key("Restart Management Services", "systemctl was not found.", "<Esc> Close");
        return 0;
    }
    argv[n++] = ctl;
    argv[n++] = "restart";
    if (unit_loaded("pveproxy.service"))
        argv[n++] = "pveproxy";
    if (unit_loaded("pvedaemon.service"))
        argv[n++] = "pvedaemon";
    if (unit_loaded("pvestatd.service"))
        argv[n++] = "pvestatd";
    if (n == 2) {
        dialog_key("Restart Management Services",
                   "pveproxy, pvedaemon, and pvestatd are not installed.\n"
                   "This host is not running the Proxmox API.",
                   "<Esc> Close");
        return 0;
    }
    argv[n] = NULL;
    dialog_flash("Restart Management Services", "Restarting management services...");
    rc = run_capture(argv, out, sizeof out);
    format_cmd_result(rc, out, msg, sizeof msg);
    dialog_key("Restart Management Services", msg, "<Esc> Close");
    return ui_stop ? ACT_STOP : 0;
}

void actions_system_menu(metrics_t *m)
{
    static const char *items[] = {
        "Configure Management Network",
        "Configure Hostname",
        "Configure Root Password",
        "Restart Management Network",
        "Restart Management Services",
        "Test Management Network",
        "Troubleshooting Options",
        "View System Logs",
        "Drop to local shell"
    };
    int sel = 0;

    for (;;) {
        char subtitle[160];
        int rc;

        if (ui_stop)
            return;
        snprintf(subtitle, sizeof subtitle, "Host %s", m->hostname);
        rc = menu_choose("System Customization", subtitle, items, 9, &sel);
        if (rc == ACT_BACK || rc == ACT_CLOSE || rc == ACT_STOP)
            return;
        if (rc == 0) {
            int sub = configure_network(m);
            if (sub == ACT_CLOSE || sub == ACT_STOP)
                return;
        } else if (rc == 1) {
            int sub = configure_hostname(m);
            if (sub == ACT_CLOSE || sub == ACT_STOP)
                return;
        } else if (rc == 2) {
            int sub = configure_root_password();
            if (sub == ACT_CLOSE || sub == ACT_STOP)
                return;
        } else if (rc == 3) {
            int sub = restart_network(m);
            if (sub == ACT_CLOSE || sub == ACT_STOP)
                return;
        } else if (rc == 4) {
            int sub = restart_services();
            if (sub == ACT_CLOSE || sub == ACT_STOP)
                return;
        } else if (rc == 5) {
            test_network(m);
        } else if (rc == 6) {
            int sub = troubleshoot();
            if (sub == ACT_EXIT)
                ui_stop = 1;
            if (sub == ACT_CLOSE || sub == ACT_STOP || sub == ACT_EXIT)
                return;
        } else if (rc == 7) {
            int sub = view_logs();
            if (sub == ACT_CLOSE || sub == ACT_STOP)
                return;
        } else if (rc == 8) {
            maybe_shell();
        }
    }
}

void actions_power_menu(const metrics_t *m)
{
    modal_enter();
    for (;;) {
        int rows, cols, h = 12, w = 54, ch;
        char host[160];
        WINDOW *win;

        if (ui_stop) {
            modal_leave();
            return;
        }
        getmaxyx(stdscr, rows, cols);
        if (h > rows - 2)
            h = rows - 2;
        if (w > cols - 2)
            w = cols - 2;
        if (h < 12 || w < 36) {
            if (wait_too_small() == ACT_BACK) {
                modal_leave();
                return;
            }
            continue;
        }
        win = panel_open(h, w, "Power Options");
        if (!win) {
            if (wait_too_small() == ACT_BACK) {
                modal_leave();
                return;
            }
            continue;
        }
        snprintf(host, sizeof host, "Host %s", m->hostname);
        panel_row(win, 3, ui_attr_header(), host, 2);
        panel_row(win, 5, ui_attr_text(), "[R] Reboot", 4);
        panel_row(win, 6, ui_attr_text(), "[S] Shut Down", 4);
        panel_row(win, 7, ui_attr_text(), "[Esc] Cancel", 4);
        panel_row(win, h - 3, ui_attr_header(), "This takes effect immediately.", 2);
        panel_row(win, h - 2, ui_attr_bar(), "[R] Reboot   [S] Shut Down   [Esc] Cancel", 2);
        wrefresh(win);
        ch = ui_getch(win);
        panel_close(win);
        if (ch == KEY_RESIZE) {
            draw_backdrop();
            continue;
        }
        if (ch == 27 || ch == 'q' || ch == 'Q' || ch == KEY_F(12) || ui_stop) {
            modal_leave();
            return;
        }
        if (ch == 'r' || ch == 'R') {
            modal_leave();
            do_power("reboot", "Rebooting...");
            return;
        }
        if (ch == 's' || ch == 'S') {
            modal_leave();
            do_power("poweroff", "Shutting down...");
            return;
        }
    }
}
