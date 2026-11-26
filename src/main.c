#define _GNU_SOURCE

#include "actions.h"
#include "metrics.h"

#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

volatile sig_atomic_t ui_stop = 0;

static void on_signal(int sig)
{
    (void)sig;
    ui_stop = 1;
}

static void restore_terminal(void)
{
    if (!isendwin())
        endwin();
}

static void install_signals(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    signal(SIGINT, SIG_IGN);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
}

static void bind_fn_keys(void)
{
    static const char *f2[] = { "\033OQ", "\033[12~", "\033[[B", NULL };
    static const char *f12[] = { "\033[24~", NULL };
    int i;

    for (i = 0; f2[i]; i++)
        define_key(f2[i], KEY_F(2));
    for (i = 0; f12[i]; i++)
        define_key(f12[i], KEY_F(12));
}

/* An unrecognized function key is Escape plus leftovers. Drain them so a
   trailing Q cannot be read as a command on the next tick. */
static int dashboard_getch(void)
{
    int ch = getch();

    if (ch != 27)
        return ch;
    timeout(0);
    while (getch() != ERR)
        ;
    timeout(1000);
    return ERR;
}

static unsigned long long sub_floor(unsigned long long total, unsigned long long avail)
{
    return (avail >= total) ? 0 : (total - avail);
}

static double used_pct(unsigned long long used, unsigned long long total)
{
    double pct;

    if (total == 0)
        return 0;
    pct = (100.0 * (double)used) / (double)total;
    if (pct < 0)
        pct = 0;
    if (pct > 100)
        pct = 100;
    return pct;
}

static int bar_width_for(int maxw)
{
    int bw = 18;

    if (maxw < 36)
        bw = maxw - 16;
    if (bw < 8)
        bw = 8;
    if (bw > 18)
        bw = 18;
    return bw;
}

static int draw_text(int y, int y1, int x, int w, const char *text, int attr)
{
    char fit[192];

    if (y > y1 || w <= 0 || y < 0)
        return y;
    metrics_fit(fit, sizeof fit, text ? text : "", w);
    attrset(attr);
    mvhline(y, x, ' ', w);
    mvaddnstr(y, x, fit, w);
    return y + 1;
}

static int draw_section(int y, int y1, int x, int w, const char *title)
{
    return draw_text(y, y1, x, w, title, ui_attr_header());
}

static int draw_kv(int y, int y1, int x, int w, const char *key, const char *val)
{
    char fit_key[32];
    char fit_val[160];
    int keyw = 10;

    if (y > y1 || w <= 0 || y < 0)
        return y;
    if (keyw > w)
        keyw = w;
    metrics_fit(fit_key, sizeof fit_key, key ? key : "", keyw);
    attrset(ui_attr_text());
    mvhline(y, x, ' ', w);
    mvaddnstr(y, x, fit_key, keyw);
    if (w > keyw + 1) {
        metrics_fit(fit_val, sizeof fit_val, val ? val : "", w - keyw - 1);
        attrset(ui_attr_value());
        mvaddnstr(y, x + keyw + 1, fit_val, w - keyw - 1);
    }
    return y + 1;
}

static int draw_gauge(int y, int y1, int x, int w, double pct, const char *suffix)
{
    char bar[24];
    char line[128];
    int bw;

    if (y > y1 || w <= 0)
        return y;
    bw = bar_width_for(w);
    metrics_bar(pct, bar, sizeof bar, bw);
    snprintf(line, sizeof line, "%s %s", bar, suffix ? suffix : "");
    return draw_text(y, y1, x, w, line, ui_attr_value());
}

static int net_scroll;

static void draw_left(const metrics_t *m, int y, int y1, int x, int w)
{
    char buf[160];
    int i, room, fit, above, below;

    y = draw_section(y, y1, x, w, "System Information");
    y = draw_kv(y, y1, x, w, "Hostname", m->hostname);
    if (m->proxmox && m->product[0])
        y = draw_kv(y, y1, x, w, "Product", m->product);
    if (m->proxmox && m->primary >= 0 && m->primary < m->iface_count &&
        m->ifaces[m->primary].ipv4[0]) {
        snprintf(buf, sizeof buf, "https://%s:8006", m->ifaces[m->primary].ipv4);
        y = draw_kv(y, y1, x, w, "Web UI", buf);
    }
    y = draw_kv(y, y1, x, w, "CPU", m->cpu_model);
    if (m->cpu_cores > 0)
        snprintf(buf, sizeof buf, "%d", m->cpu_cores);
    else
        snprintf(buf, sizeof buf, "unknown");
    y = draw_kv(y, y1, x, w, "Cores", buf);
    if (m->mem_valid)
        metrics_format_gib(m->mem_total, buf, sizeof buf);
    else
        snprintf(buf, sizeof buf, "n/a");
    y = draw_kv(y, y1, x, w, "Memory", buf);
    if (y <= y1)
        y++;

    y = draw_section(y, y1, x, w, "Management Network");
    if (m->gateway[0] &&
        (m->primary < 0 || m->primary >= m->iface_count ||
         m->ifaces[m->primary].gateway[0] == '\0')) {
        y = draw_kv(y, y1, x, w, "Gateway", m->gateway);
    }
    if (m->iface_count <= 0) {
        net_scroll = 0;
        draw_kv(y, y1, x, w, "Status", "No active interfaces");
        return;
    }

    room = (y <= y1) ? (y1 - y + 1) : 0;
    fit = m->iface_count;
    while (fit > 1) {
        int lines = fit * 4 + (fit - 1);
        int hint = (m->iface_count > fit) ? 1 : 0;

        if (lines + hint <= room)
            break;
        fit--;
    }
    if (net_scroll > m->iface_count - fit)
        net_scroll = m->iface_count - fit;
    if (net_scroll < 0)
        net_scroll = 0;

    for (i = 0; i < fit; i++) {
        const net_iface_t *n = &m->ifaces[net_scroll + i];
        int attr;

        if (y + 3 > y1)
            break;
        snprintf(buf, sizeof buf, "%s  %s%s",
                 n->name,
                 n->link_up ? "UP" : "DOWN",
                 (net_scroll + i == m->primary) ? "  primary" : "");
        attr = (net_scroll + i == m->primary) ? ui_attr_header() : ui_attr_value();
        y = draw_text(y, y1, x, w, buf, attr);
        y = draw_kv(y, y1, x, w, "IPv4", n->ipv4[0] ? n->ipv4 : "none");
        y = draw_kv(y, y1, x, w, "Netmask", n->netmask[0] ? n->netmask : "none");
        y = draw_kv(y, y1, x, w, "Gateway", n->gateway[0] ? n->gateway : "none");
        if (i + 1 < fit && y <= y1)
            y++;
    }
    above = net_scroll;
    below = m->iface_count - (net_scroll + fit);
    if (below < 0)
        below = 0;
    if (above > 0 && below > 0)
        snprintf(buf, sizeof buf, "Up/Down  %d above, %d below", above, below);
    else if (below > 0)
        snprintf(buf, sizeof buf, "Up/Down  %d more", below);
    else if (above > 0)
        snprintf(buf, sizeof buf, "Up/Down  %d above", above);
    else
        return;
    draw_kv(y, y1, x, w, "Status", buf);
}

static void draw_right(const metrics_t *m, int y, int y1, int x, int w)
{
    char suffix[64];
    char title[80];
    const net_iface_t *net = NULL;

    y = draw_section(y, y1, x, w, "CPU");
    if (m->cpu_valid)
        snprintf(suffix, sizeof suffix, "%5.1f%%", m->cpu_pct);
    else
        snprintf(suffix, sizeof suffix, "n/a");
    y = draw_gauge(y, y1, x, w, m->cpu_valid ? m->cpu_pct : 0, suffix);
    snprintf(suffix, sizeof suffix, "%.2f   %.2f   %.2f", m->load1, m->load5, m->load15);
    y = draw_kv(y, y1, x, w, "Load", suffix);
    if (y <= y1)
        y++;

    y = draw_section(y, y1, x, w, "Memory");
    if (!m->mem_valid) {
        y = draw_kv(y, y1, x, w, "Status", "n/a");
    } else {
        unsigned long long used = sub_floor(m->mem_total, m->mem_avail);
        metrics_format_gib_pair(used, m->mem_total, suffix, sizeof suffix);
        y = draw_gauge(y, y1, x, w, used_pct(used, m->mem_total), suffix);
    }
    if (y <= y1)
        y++;

    y = draw_section(y, y1, x, w, "Swap");
    if (!m->swap_valid) {
        y = draw_kv(y, y1, x, w, "Status", "n/a");
    } else if (m->swap_total == 0) {
        y = draw_kv(y, y1, x, w, "Status", "not configured");
    } else {
        unsigned long long used = sub_floor(m->swap_total, m->swap_free);
        metrics_format_gib_pair(used, m->swap_total, suffix, sizeof suffix);
        y = draw_gauge(y, y1, x, w, used_pct(used, m->swap_total), suffix);
    }
    if (y <= y1)
        y++;

    y = draw_section(y, y1, x, w, "Storage (/)");
    if (!m->disk_valid) {
        y = draw_kv(y, y1, x, w, "Status", "n/a");
    } else {
        metrics_format_gib_pair(m->disk_used, m->disk_total, suffix, sizeof suffix);
        y = draw_gauge(y, y1, x, w, used_pct(m->disk_used, m->disk_total), suffix);
    }
    if (y <= y1)
        y++;

    if (m->primary >= 0 && m->primary < m->iface_count) {
        net = &m->ifaces[m->primary];
        snprintf(title, sizeof title, "Network (%s)", net->name);
    } else {
        snprintf(title, sizeof title, "Network");
    }
    y = draw_section(y, y1, x, w, title);
    if (!net) {
        draw_kv(y, y1, x, w, "Status", "n/a");
        return;
    }
    metrics_format_rate(net->rx_bps, suffix, sizeof suffix);
    y = draw_kv(y, y1, x, w, "RX", suffix);
    metrics_format_rate(net->tx_bps, suffix, sizeof suffix);
    draw_kv(y, y1, x, w, "TX", suffix);
}

static void draw_banner(const metrics_t *m, int cols)
{
    char up[32];
    char left[DCUI_NAME_LEN * 2 + 4];
    char fit[DCUI_NAME_LEN * 2];
    int up_w, right_x, left_max;

    if (cols <= 0)
        return;
    attrset(ui_attr_bar());
    mvhline(0, 0, ' ', cols);
    metrics_format_uptime(m->uptime_sec, up, sizeof up);
    up_w = (int)strlen(up);
    right_x = cols - up_w - 1;
    if (right_x < 1)
        right_x = 1;
    snprintf(left, sizeof left, "%s  %s", m->os_name, m->kernel);
    left_max = right_x - 2;
    if (left_max < 1)
        left_max = 1;
    metrics_fit(fit, sizeof fit, left, left_max);
    mvaddnstr(0, 1, fit, left_max);
    if (right_x > 1 && right_x + up_w <= cols)
        mvaddnstr(0, right_x, up, up_w);
}

static void draw_bottom(int row, int cols)
{
    const char *f2 = "<F2> Customize System/View Logs";
    const char *f12 = "<F12> Shut Down/Restart";
    int f12w = (int)strlen(f12);
    int f12x;

    if (row < 0 || cols <= 0)
        return;
    attrset(ui_attr_bar());
    mvhline(row, 0, ' ', cols);
    mvaddnstr(row, 1, f2, cols > 2 ? cols - 2 : 0);
    f12x = cols - f12w - 1;
    if (f12x > (int)strlen(f2) + 2)
        mvaddnstr(row, f12x, f12, f12w);
}

static void draw_screen(const metrics_t *m)
{
    int rows, cols, mid, y0, y1, left_w, right_w;

    getmaxyx(stdscr, rows, cols);
    erase();
    draw_banner(m, cols);
    if (rows > 1)
        draw_bottom(rows - 1, cols);

    mid = cols / 2;
    y0 = 2;
    y1 = rows - 3;
    if (y1 >= y0 && mid > 4) {
        attrset(ui_attr_header());
        mvvline(y0, mid, ACS_VLINE, y1 - y0 + 1);
        left_w = mid - 3;
        right_w = cols - (mid + 2) - 1;
        if (left_w < 0)
            left_w = 0;
        if (right_w < 0)
            right_w = 0;
        draw_left(m, y0, y1, 2, left_w);
        draw_right(m, y0, y1, mid + 2, right_w);
    }
    attrset(ui_attr_text());
    refresh();
}

enum { UI_MIN_ROWS = 23, UI_MIN_COLS = 80 };

static void draw_too_small(void)
{
    int rows, cols, i, y, n, x;
    char size[64];
    const char *msg[4];

    getmaxyx(stdscr, rows, cols);
    erase();
    if (rows > 0 && cols > 0) {
        attrset(ui_attr_bar());
        mvhline(0, 0, ' ', cols);
        mvaddnstr(0, cols > 1 ? 1 : 0, "linux-dcui", cols > 1 ? cols - 1 : cols);
    }
    snprintf(size, sizeof size, "This terminal is %dx%d.", cols, rows);
    msg[0] = "Terminal too small";
    msg[1] = size;
    msg[2] = "Minimum size is 80x23.";
    msg[3] = "Resize the window.";
    y = rows / 2 - 2;
    if (y < 1)
        y = 1;
    for (i = 0; i < 4; i++) {
        if (y + i >= rows || cols <= 0)
            break;
        n = (int)strlen(msg[i]);
        x = (cols - n) / 2;
        if (x < 0)
            x = 0;
        attrset((i == 0) ? ui_attr_header() : ui_attr_text());
        mvaddnstr(y + i, x, msg[i], cols - x);
    }
    refresh();
}

int main(void)
{
    metrics_t metrics;

    setlocale(LC_ALL, "");
    setlocale(LC_NUMERIC, "C");
    install_signals();
    metrics_init(&metrics);

    if (initscr() == NULL)
        return 1;
    atexit(restore_terminal);
    raw();
    noecho();
    keypad(stdscr, TRUE);
    timeout(1000);
    curs_set(0);
    set_escdelay(50);
    bind_fn_keys();
    ui_init_colors();
    ui_note_activity();
    if (ui_has_color)
        bkgd((chtype)COLOR_PAIR(CP_TEXT));

    while (!ui_stop) {
        int rows, cols, ch;

        if (ui_catch_idle())
            continue;

        getmaxyx(stdscr, rows, cols);
        if (rows < UI_MIN_ROWS || cols < UI_MIN_COLS)
            draw_too_small();
        else {
            metrics_refresh(&metrics);
            draw_screen(&metrics);
        }

        ch = dashboard_getch();
        if (ui_stop)
            break;
        if (ch == KEY_RESIZE) {
            clear();
            continue;
        }
        if (ch != ERR)
            ui_note_activity();
        if (ch == ERR || rows < UI_MIN_ROWS || cols < UI_MIN_COLS)
            continue;
        if (ch == KEY_UP || ch == 'k' || ch == KEY_PPAGE) {
            if (ch == KEY_PPAGE)
                net_scroll -= 3;
            else if (net_scroll > 0)
                net_scroll--;
            if (net_scroll < 0)
                net_scroll = 0;
            continue;
        }
        if (ch == KEY_DOWN || ch == 'j' || ch == KEY_NPAGE) {
            net_scroll += (ch == KEY_NPAGE) ? 3 : 1;
            continue;
        }
        if (ch == KEY_HOME) {
            net_scroll = 0;
            continue;
        }
        if (ch == KEY_END) {
            net_scroll = DCUI_MAX_IFACES;
            continue;
        }
        if (ch == KEY_F(2) || ch == KEY_F(12)) {
            if (actions_authenticate() == 0) {
                if (ch == KEY_F(2))
                    actions_system_menu(&metrics);
                else
                    actions_power_menu(&metrics);
            }
            timeout(1000);
            curs_set(0);
        }
    }

    endwin();
    return 0;
}
