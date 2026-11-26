#define _GNU_SOURCE

#include "metrics.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

void metrics_copy(char *dst, size_t dstlen, const char *src)
{
    if (dstlen == 0)
        return;
    if (!src)
        src = "";
    snprintf(dst, dstlen, "%s", src);
}

void metrics_fit(char *dst, size_t dstlen, const char *src, int cols)
{
    size_t limit;

    if (dstlen == 0)
        return;
    if (!src)
        src = "";
    if (cols < 0)
        cols = 0;
    limit = (size_t)cols;
    if (limit >= dstlen)
        limit = dstlen - 1;

    if (strlen(src) <= limit) {
        memcpy(dst, src, strlen(src) + 1);
        return;
    }
    if (limit <= 3) {
        memcpy(dst, src, limit);
        dst[limit] = '\0';
        return;
    }
    memcpy(dst, src, limit - 3);
    memcpy(dst + (limit - 3), "...", 4);
}

void metrics_format_uptime(long sec, char *buf, size_t len)
{
    long days, hours, mins;

    if (len == 0)
        return;
    if (sec < 0)
        sec = 0;
    days = sec / 86400;
    hours = (sec % 86400) / 3600;
    mins = (sec % 3600) / 60;
    snprintf(buf, len, "%ldd %02ldh %02ldm", days, hours, mins);
}

void metrics_format_gib(unsigned long long bytes, char *buf, size_t len)
{
    double gib = (double)bytes / (1024.0 * 1024.0 * 1024.0);
    snprintf(buf, len, "%.1f GiB", gib);
}

void metrics_format_gib_pair(unsigned long long used, unsigned long long total,
                             char *buf, size_t len)
{
    double u = (double)used / (1024.0 * 1024.0 * 1024.0);
    double t = (double)total / (1024.0 * 1024.0 * 1024.0);
    snprintf(buf, len, "%.1f / %.1f GiB", u, t);
}

void metrics_format_rate(double bytes_per_sec, char *buf, size_t len)
{
    if (bytes_per_sec < 0) {
        snprintf(buf, len, "n/a");
        return;
    }
    if (bytes_per_sec >= 1024.0 * 1024.0)
        snprintf(buf, len, "%.1f MB/s", bytes_per_sec / (1024.0 * 1024.0));
    else
        snprintf(buf, len, "%.1f KB/s", bytes_per_sec / 1024.0);
}

void metrics_bar(double pct, char *buf, size_t buflen, int width)
{
    int inner, fill, i;

    if (buflen == 0)
        return;
    if (width < 2)
        width = 2;
    if ((size_t)width >= buflen)
        width = (int)buflen - 1;
    if (pct < 0)
        pct = 0;
    if (pct > 100)
        pct = 100;

    inner = width - 2;
    fill = (int)((pct / 100.0) * (double)inner + 0.5);
    if (fill > inner)
        fill = inner;
    if (fill < 0)
        fill = 0;

    buf[0] = '[';
    for (i = 0; i < inner; i++)
        buf[1 + i] = (i < fill) ? '|' : '.';
    buf[width - 1] = ']';
    buf[width] = '\0';
}

static void strip_inplace(char *s)
{
    char *start;
    size_t n;

    if (!s)
        return;
    start = s;
    while (*start == ' ' || *start == '\t')
        start++;
    if (start != s)
        memmove(s, start, strlen(start) + 1);
    n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' ||
                     s[n - 1] == ' ' || s[n - 1] == '\t')) {
        s[--n] = '\0';
    }
}

static void value_after_colon(const char *line, char *out, size_t outlen)
{
    const char *p = strchr(line, ':');
    if (!p) {
        metrics_copy(out, outlen, "");
        return;
    }
    metrics_copy(out, outlen, p + 1);
    strip_inplace(out);
}

static void unquote_assign(const char *in, char *out, size_t outlen)
{
    size_t i = 0;

    if (outlen == 0)
        return;
    if (*in == '"') {
        in++;
        while (*in && *in != '"' && i + 1 < outlen) {
            if (*in == '\\' && in[1])
                in++;
            out[i++] = *in++;
        }
        out[i] = '\0';
        return;
    }
    metrics_copy(out, outlen, in);
    strip_inplace(out);
}

static int valid_ifname(const char *s)
{
    size_t n, i;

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

static int read_u64_file(const char *path, unsigned long long *out)
{
    FILE *f;
    int n;

    f = fopen(path, "r");
    if (!f)
        return -1;
    n = fscanf(f, "%llu", out);
    fclose(f);
    return n == 1 ? 0 : -1;
}

static void read_hostname(metrics_t *m)
{
    m->hostname[0] = '\0';
    if (gethostname(m->hostname, sizeof m->hostname) != 0)
        metrics_copy(m->hostname, sizeof m->hostname, "unknown");
    m->hostname[sizeof m->hostname - 1] = '\0';
    if (m->hostname[0] == '\0')
        metrics_copy(m->hostname, sizeof m->hostname, "unknown");
}

static void read_os(metrics_t *m)
{
    FILE *f;
    char line[256];
    char pretty[DCUI_NAME_LEN];
    char name[DCUI_NAME_LEN];

    pretty[0] = '\0';
    name[0] = '\0';
    f = fopen("/etc/os-release", "r");
    if (!f) {
        metrics_copy(m->os_name, sizeof m->os_name, "Linux");
        return;
    }
    while (fgets(line, sizeof line, f)) {
        strip_inplace(line);
        if (strncmp(line, "PRETTY_NAME=", 12) == 0)
            unquote_assign(line + 12, pretty, sizeof pretty);
        else if (strncmp(line, "NAME=", 5) == 0 && name[0] == '\0')
            unquote_assign(line + 5, name, sizeof name);
    }
    fclose(f);
    if (pretty[0])
        metrics_copy(m->os_name, sizeof m->os_name, pretty);
    else if (name[0])
        metrics_copy(m->os_name, sizeof m->os_name, name);
    else
        metrics_copy(m->os_name, sizeof m->os_name, "Linux");
}

static void read_kernel(metrics_t *m)
{
    struct utsname u;

    if (uname(&u) == 0)
        metrics_copy(m->kernel, sizeof m->kernel, u.release);
    else
        metrics_copy(m->kernel, sizeof m->kernel, "unknown");
}

static void read_cpuinfo(metrics_t *m)
{
    FILE *f;
    char line[256];
    char model[DCUI_NAME_LEN];
    char hardware[DCUI_NAME_LEN];
    int count = 0;

    model[0] = '\0';
    hardware[0] = '\0';
    f = fopen("/proc/cpuinfo", "r");
    if (f) {
        while (fgets(line, sizeof line, f)) {
            strip_inplace(line);
            if (strncmp(line, "processor", 9) == 0 &&
                (line[9] == ':' || line[9] == '\t' || line[9] == ' ')) {
                count++;
            } else if (model[0] == '\0' && strncmp(line, "model name", 10) == 0) {
                value_after_colon(line, model, sizeof model);
            } else if (hardware[0] == '\0' && strncmp(line, "Hardware", 8) == 0) {
                value_after_colon(line, hardware, sizeof hardware);
            }
        }
        fclose(f);
    }
    if (model[0] == '\0' && hardware[0])
        metrics_copy(model, sizeof model, hardware);
    if (model[0] == '\0')
        metrics_copy(model, sizeof model, "Unknown");
    metrics_copy(m->cpu_model, sizeof m->cpu_model, model);

    if (count <= 0) {
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        count = (n > 0 && n < 100000) ? (int)n : 0;
    }
    m->cpu_cores = count;
}

static void read_sysinfo_stats(metrics_t *m)
{
    struct sysinfo si;

    if (sysinfo(&si) != 0) {
        m->uptime_sec = 0;
        m->load1 = m->load5 = m->load15 = 0;
        return;
    }
    m->uptime_sec = (long)si.uptime;
    m->load1 = (double)si.loads[0] / (double)(1 << SI_LOAD_SHIFT);
    m->load5 = (double)si.loads[1] / (double)(1 << SI_LOAD_SHIFT);
    m->load15 = (double)si.loads[2] / (double)(1 << SI_LOAD_SHIFT);
}

static void read_meminfo(metrics_t *m)
{
    FILE *f;
    char line[256];
    unsigned long long total = 0, avail = 0, free_kb = 0, buffers = 0, cached = 0;
    unsigned long long swap_total = 0, swap_free = 0;
    int saw_total = 0, saw_avail = 0, saw_free = 0, saw_buffers = 0, saw_cached = 0;
    int saw_swap = 0, saw_swap_free = 0;

    m->mem_valid = 0;
    m->swap_valid = 0;
    f = fopen("/proc/meminfo", "r");
    if (!f)
        return;
    while (fgets(line, sizeof line, f)) {
        unsigned long long v;
        if (sscanf(line, "MemTotal: %llu", &v) == 1) {
            total = v;
            saw_total = 1;
        } else if (sscanf(line, "MemAvailable: %llu", &v) == 1) {
            avail = v;
            saw_avail = 1;
        } else if (sscanf(line, "MemFree: %llu", &v) == 1) {
            free_kb = v;
            saw_free = 1;
        } else if (sscanf(line, "Buffers: %llu", &v) == 1) {
            buffers = v;
            saw_buffers = 1;
        } else if (sscanf(line, "Cached: %llu", &v) == 1) {
            cached = v;
            saw_cached = 1;
        } else if (sscanf(line, "SwapTotal: %llu", &v) == 1) {
            swap_total = v;
            saw_swap = 1;
        } else if (sscanf(line, "SwapFree: %llu", &v) == 1) {
            swap_free = v;
            saw_swap_free = 1;
        }
    }
    fclose(f);

    if (saw_total) {
        if (!saw_avail) {
            avail = 0;
            if (saw_free)
                avail += free_kb;
            if (saw_buffers)
                avail += buffers;
            if (saw_cached)
                avail += cached;
        }
        if (avail > total)
            avail = total;
        m->mem_total = total * 1024ull;
        m->mem_avail = avail * 1024ull;
        m->mem_valid = 1;
    }
    if (saw_swap) {
        if (!saw_swap_free || swap_free > swap_total)
            swap_free = swap_total;
        m->swap_total = swap_total * 1024ull;
        m->swap_free = swap_free * 1024ull;
        m->swap_valid = 1;
    }
}

static void read_cpu_stat(metrics_t *m)
{
    FILE *f;
    char line[256];
    unsigned long long v[8];
    unsigned long long total, idle;
    int n, i;

    f = fopen("/proc/stat", "r");
    if (!f) {
        m->cpu_valid = 0;
        return;
    }
    if (!fgets(line, sizeof line, f)) {
        fclose(f);
        m->cpu_valid = 0;
        return;
    }
    fclose(f);
    if (strncmp(line, "cpu ", 4) != 0) {
        m->cpu_valid = 0;
        return;
    }
    memset(v, 0, sizeof v);
    n = sscanf(line + 4, "%llu %llu %llu %llu %llu %llu %llu %llu",
               &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
    if (n < 4) {
        m->cpu_valid = 0;
        return;
    }
    total = 0;
    for (i = 0; i < n && i < 8; i++)
        total += v[i];
    idle = v[3];
    if (n > 4)
        idle += v[4];

    if (m->cpu_have_prev && total >= m->cpu_total && idle >= m->cpu_idle) {
        unsigned long long dtot = total - m->cpu_total;
        unsigned long long didle = idle - m->cpu_idle;
        if (dtot > 0) {
            double pct = 100.0 * (1.0 - ((double)didle / (double)dtot));
            if (pct < 0)
                pct = 0;
            if (pct > 100)
                pct = 100;
            m->cpu_pct = pct;
            m->cpu_valid = 1;
        } else {
            m->cpu_valid = 0;
        }
    } else {
        m->cpu_valid = 0;
    }
    m->cpu_total = total;
    m->cpu_idle = idle;
    m->cpu_have_prev = 1;
}

static void read_disk(metrics_t *m)
{
    struct statvfs vfs;
    unsigned long long fr, blocks, bfree;

    m->disk_valid = 0;
    m->disk_total = 0;
    m->disk_used = 0;
    if (statvfs("/", &vfs) != 0)
        return;
    fr = vfs.f_frsize ? (unsigned long long)vfs.f_frsize
                      : (unsigned long long)vfs.f_bsize;
    if (fr == 0)
        return;
    blocks = (unsigned long long)vfs.f_blocks;
    bfree = (unsigned long long)vfs.f_bfree;
    if (blocks > ~0ULL / fr || bfree > ~0ULL / fr)
        return;
    m->disk_total = blocks * fr;
    bfree *= fr;
    m->disk_used = m->disk_total > bfree ? m->disk_total - bfree : 0;
    m->disk_valid = 1;
}

/*
 * /proc/net/route prints gateway as the in-memory big-endian address,
 * formatted with %08X. Assigning that value to in_addr.s_addr matches
 * inet_ntop on both little- and big-endian Linux.
 */
static void format_route_ip(unsigned int raw, char *buf, size_t len)
{
    struct in_addr addr;
    char tmp[INET_ADDRSTRLEN];

    addr.s_addr = raw;
    if (inet_ntop(AF_INET, &addr, tmp, sizeof tmp) == NULL) {
        if (len)
            buf[0] = '\0';
        return;
    }
    metrics_copy(buf, len, tmp);
}

static void read_default_route(metrics_t *m)
{
    FILE *f;
    char line[256];
    int have = 0;
    unsigned int best_metric = 0;
    unsigned int best_gw = 0;
    char best_if[DCUI_IFACE_LEN];

    m->gateway[0] = '\0';
    m->gateway_iface[0] = '\0';
    best_if[0] = '\0';

    f = fopen("/proc/net/route", "r");
    if (!f)
        return;
    if (!fgets(line, sizeof line, f)) {
        fclose(f);
        return;
    }
    while (fgets(line, sizeof line, f)) {
        char ifn[64];
        unsigned int dest = 0, gw = 0, flags = 0, refcnt = 0, use = 0, metric = 0, mask = 0;
        int n;

        n = sscanf(line, "%63s %x %x %x %u %u %u %x",
                   ifn, &dest, &gw, &flags, &refcnt, &use, &metric, &mask);
        (void)mask;
        if (n < 4)
            continue;
        /* RTF_UP is 0x1. Destination 0 is the default route. */
        if (dest != 0 || (flags & 0x1u) == 0 || gw == 0)
            continue;
        if (!valid_ifname(ifn))
            continue;
        if (!have || metric < best_metric) {
            have = 1;
            best_metric = metric;
            best_gw = gw;
            metrics_copy(best_if, sizeof best_if, ifn);
        }
    }
    fclose(f);
    if (!have)
        return;
    format_route_ip(best_gw, m->gateway, sizeof m->gateway);
    metrics_copy(m->gateway_iface, sizeof m->gateway_iface, best_if);
}

static int find_iface(net_iface_t *list, int count, const char *name)
{
    int i;
    for (i = 0; i < count; i++) {
        if (strcmp(list[i].name, name) == 0)
            return i;
    }
    return -1;
}

static void ensure_iface(metrics_t *m, const char *name, unsigned int flags)
{
    int idx;

    if (!valid_ifname(name))
        return;
    if (flags & IFF_LOOPBACK)
        return;
    if ((flags & IFF_UP) == 0)
        return;
    idx = find_iface(m->ifaces, m->iface_count, name);
    if (idx >= 0) {
        if (flags & IFF_RUNNING)
            m->ifaces[idx].link_up = 1;
        return;
    }
    if (m->iface_count >= DCUI_MAX_IFACES)
        return;
    idx = m->iface_count++;
    memset(&m->ifaces[idx], 0, sizeof m->ifaces[idx]);
    metrics_copy(m->ifaces[idx].name, sizeof m->ifaces[idx].name, name);
    m->ifaces[idx].link_up = (flags & IFF_RUNNING) ? 1 : 0;
    m->ifaces[idx].rx_bps = -1;
    m->ifaces[idx].tx_bps = -1;
}

static void read_ifaces(metrics_t *m)
{
    struct ifaddrs *ifa = NULL;
    struct ifaddrs *p;

    m->iface_count = 0;
    if (getifaddrs(&ifa) != 0)
        return;

    for (p = ifa; p; p = p->ifa_next) {
        if (!p->ifa_name)
            continue;
        ensure_iface(m, p->ifa_name, p->ifa_flags);
    }
    for (p = ifa; p; p = p->ifa_next) {
        int idx;
        char addr[DCUI_ADDR_LEN];
        if (!p->ifa_name || !p->ifa_addr)
            continue;
        if (p->ifa_addr->sa_family != AF_INET)
            continue;
        idx = find_iface(m->ifaces, m->iface_count, p->ifa_name);
        if (idx < 0 || m->ifaces[idx].ipv4[0] != '\0')
            continue;
        if (inet_ntop(AF_INET, &((struct sockaddr_in *)p->ifa_addr)->sin_addr,
                      addr, sizeof addr) == NULL)
            continue;
        metrics_copy(m->ifaces[idx].ipv4, sizeof m->ifaces[idx].ipv4, addr);
        if (p->ifa_netmask && p->ifa_netmask->sa_family == AF_INET) {
            if (inet_ntop(AF_INET,
                          &((struct sockaddr_in *)p->ifa_netmask)->sin_addr,
                          addr, sizeof addr) != NULL)
                metrics_copy(m->ifaces[idx].netmask, sizeof m->ifaces[idx].netmask, addr);
        }
    }
    freeifaddrs(ifa);
}

static void read_iface_counters(net_iface_t *iface)
{
    char path[128];
    int n;

    iface->have_bytes = 0;
    if (!valid_ifname(iface->name))
        return;
    n = snprintf(path, sizeof path, "/sys/class/net/%s/statistics/rx_bytes", iface->name);
    if (n < 0 || (size_t)n >= sizeof path)
        return;
    if (read_u64_file(path, &iface->rx_bytes) != 0)
        return;
    n = snprintf(path, sizeof path, "/sys/class/net/%s/statistics/tx_bytes", iface->name);
    if (n < 0 || (size_t)n >= sizeof path)
        return;
    if (read_u64_file(path, &iface->tx_bytes) != 0)
        return;
    iface->have_bytes = 1;
}

static void apply_rates(metrics_t *m, const net_iface_t *prev, int prev_count, double dt)
{
    int i;

    for (i = 0; i < m->iface_count; i++) {
        int j;
        net_iface_t *cur = &m->ifaces[i];
        read_iface_counters(cur);
        cur->rx_bps = -1;
        cur->tx_bps = -1;
        if (!cur->have_bytes || dt <= 0)
            continue;
        for (j = 0; j < prev_count; j++) {
            if (strcmp(prev[j].name, cur->name) != 0 || !prev[j].have_bytes)
                continue;
            if (cur->rx_bytes >= prev[j].rx_bytes)
                cur->rx_bps = (double)(cur->rx_bytes - prev[j].rx_bytes) / dt;
            else
                cur->rx_bps = 0;
            if (cur->tx_bytes >= prev[j].tx_bytes)
                cur->tx_bps = (double)(cur->tx_bytes - prev[j].tx_bytes) / dt;
            else
                cur->tx_bps = 0;
            break;
        }
    }
}

static void select_primary(metrics_t *m)
{
    int i;

    m->primary = -1;
    if (m->gateway_iface[0]) {
        for (i = 0; i < m->iface_count; i++) {
            if (strcmp(m->ifaces[i].name, m->gateway_iface) == 0) {
                m->primary = i;
                metrics_copy(m->ifaces[i].gateway, sizeof m->ifaces[i].gateway, m->gateway);
                return;
            }
        }
    }
    for (i = 0; i < m->iface_count; i++) {
        if (m->ifaces[i].ipv4[0] && m->ifaces[i].link_up) {
            m->primary = i;
            return;
        }
    }
    if (m->iface_count > 0)
        m->primary = 0;
}

void metrics_init(metrics_t *m)
{
    if (!m)
        return;
    memset(m, 0, sizeof *m);
    m->primary = -1;
}

static void read_product(metrics_t *m)
{
    FILE *f;
    char line[256];
    int in_pkg = 0;

    if (!m || m->product_known)
        return;
    m->product_known = 1;
    m->proxmox = 0;
    m->product[0] = '\0';
    f = fopen("/var/lib/dpkg/status", "r");
    if (f) {
        while (fgets(line, sizeof line, f)) {
            size_t n = strlen(line);
            if (n && line[n - 1] == '\n')
                line[--n] = '\0';
            if (line[0] == '\0') {
                if (in_pkg)
                    break;
                continue;
            }
            if (strncmp(line, "Package: ", 9) == 0) {
                in_pkg = strcmp(line + 9, "pve-manager") == 0;
                continue;
            }
            if (in_pkg && strncmp(line, "Version: ", 9) == 0) {
                snprintf(m->product, sizeof m->product, "Proxmox VE %s", line + 9);
                m->proxmox = 1;
                break;
            }
        }
        fclose(f);
    }
    if (!m->proxmox && access("/usr/bin/pveversion", X_OK) == 0) {
        m->proxmox = 1;
        metrics_copy(m->product, sizeof m->product, "Proxmox VE");
    }
}

void metrics_refresh(metrics_t *m)
{
    net_iface_t prev[DCUI_MAX_IFACES];
    int prev_count;
    struct timespec now;
    double dt = 0;

    if (!m)
        return;

    prev_count = m->iface_count;
    if (prev_count < 0)
        prev_count = 0;
    if (prev_count > DCUI_MAX_IFACES)
        prev_count = DCUI_MAX_IFACES;
    if (prev_count > 0)
        memcpy(prev, m->ifaces, (size_t)prev_count * sizeof prev[0]);

    if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
        if (m->have_ts) {
            dt = (double)(now.tv_sec - m->ts_sec) +
                 (double)(now.tv_nsec - m->ts_nsec) / 1000000000.0;
            if (dt < 0)
                dt = 0;
        }
        m->ts_sec = (long long)now.tv_sec;
        m->ts_nsec = (long long)now.tv_nsec;
        m->have_ts = 1;
    }

    read_product(m);
    read_hostname(m);
    read_os(m);
    read_kernel(m);
    read_cpuinfo(m);
    read_sysinfo_stats(m);
    read_meminfo(m);
    read_cpu_stat(m);
    read_disk(m);
    read_default_route(m);
    read_ifaces(m);
    apply_rates(m, prev, prev_count, dt);
    select_primary(m);
}
