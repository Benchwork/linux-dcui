#ifndef METRICS_H
#define METRICS_H

#include <stddef.h>

#define DCUI_NAME_LEN 128
#define DCUI_IFACE_LEN 16
#define DCUI_ADDR_LEN 16
#define DCUI_MAX_IFACES 16

typedef struct {
    char name[DCUI_IFACE_LEN];
    char ipv4[DCUI_ADDR_LEN];
    char netmask[DCUI_ADDR_LEN];
    char gateway[DCUI_ADDR_LEN];
    int link_up;
    int have_bytes;
    unsigned long long rx_bytes;
    unsigned long long tx_bytes;
    double rx_bps; /* negative until a delta exists */
    double tx_bps;
} net_iface_t;

typedef struct {
    char hostname[DCUI_NAME_LEN];
    char os_name[DCUI_NAME_LEN];
    char kernel[DCUI_NAME_LEN];
    char cpu_model[DCUI_NAME_LEN];
    int cpu_cores;

    int mem_valid;
    unsigned long long mem_total;
    unsigned long long mem_avail;

    int swap_valid;
    unsigned long long swap_total;
    unsigned long long swap_free;

    double load1;
    double load5;
    double load15;
    long uptime_sec;

    int cpu_have_prev;
    int cpu_valid;
    double cpu_pct;
    unsigned long long cpu_total;
    unsigned long long cpu_idle;

    int disk_valid;
    unsigned long long disk_total;
    unsigned long long disk_used;

    net_iface_t ifaces[DCUI_MAX_IFACES];
    int iface_count;
    int primary; /* index into ifaces, or -1 */
    char gateway[DCUI_ADDR_LEN];
    char gateway_iface[DCUI_IFACE_LEN];

    int have_ts;
    long long ts_sec;
    long long ts_nsec;

    int product_known;
    int proxmox;
    char product[64];
} metrics_t;

void metrics_init(metrics_t *m);
void metrics_refresh(metrics_t *m);

void metrics_copy(char *dst, size_t dstlen, const char *src);
void metrics_fit(char *dst, size_t dstlen, const char *src, int cols);
void metrics_format_uptime(long sec, char *buf, size_t len);
void metrics_format_gib(unsigned long long bytes, char *buf, size_t len);
void metrics_format_gib_pair(unsigned long long used, unsigned long long total,
                             char *buf, size_t len);
void metrics_format_rate(double bytes_per_sec, char *buf, size_t len);
void metrics_bar(double pct, char *buf, size_t buflen, int width);

#endif
