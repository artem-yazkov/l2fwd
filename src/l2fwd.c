#include <getopt.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <netinet/in.h>

#include <rte_atomic.h>
#include <rte_eal.h>
#include <rte_ethdev.h>
#include <rte_ether.h>
#include <rte_lcore.h>
#include <rte_log.h>
#include <rte_malloc.h>
#include <rte_mbuf.h>
#include <rte_mempool.h>

#define PKT_BURST_SIZE  64
#define MSG_BURST_SIZE  64
#define PORT_IN          0
#define PORT_OUT         1
#define PORTS_CNT        2

#ifndef EXE_NAME
#   define EXE_NAME "l2fwd"
#endif

#define STRINGIFY(x) #x
#define TO_STRING(x) STRINGIFY(x)

#define CFG_MINV_LOGLEVEL       1
#define CFG_MAXV_LOGLEVEL       8
#define CFG_DFLT_LOGLEVEL       7

#define CFG_MINV_RATE_SZ_DROP   0
#define CFG_MAXV_RATE_SZ_DROP   10000
#define CFG_DFLT_RATE_SZ_DROP   0

#define CFG_MINV_RATE_SZ_RESET  0
#define CFG_MAXV_RATE_SZ_RESET  10000
#define CFG_DFLT_RATE_SZ_RESET  0

#define CFG_MINV_RATE_MS_RESET  0
#define CFG_MAXV_RATE_MS_RESET  60000
#define CFG_DFLT_RATE_MS_RESET  0

#define CFG_MINV_STAT_MS_AGGR   1
#define CFG_MAXV_STAT_MS_AGGR   1000
#define CFG_DFLT_STAT_MS_AGGR   10

#define CFG_MINV_STAT_MS_REPO   1
#define CFG_MAXV_STAT_MS_REPO   60000
#define CFG_DFLT_STAT_MS_REPO   1000

#define CFG_MAXV_FILT_IP        128

typedef struct config_s {
    bool            work_at_main;
    uint16_t        log_level;
    uint16_t        rate_sz_drop;
    uint16_t        rate_sz_reset;
    uint16_t        rate_ms_reset;
    uint16_t        stat_ms_aggr;
    uint16_t        stat_ms_repo;
    uint16_t        filt_ipv4_cnt;
    uint16_t        filt_ipv6_cnt;
    struct in_addr  filt_ipv4[CFG_MAXV_FILT_IP];
    struct in6_addr filt_ipv6[CFG_MAXV_FILT_IP];
} config_t;

typedef struct stat_msg_s {
    uint64_t        rx_packets;
    uint64_t        tx_packets;
    uint64_t        rx_bytes;
    uint64_t        tx_bytes;
    uint64_t        dx_packets;
    uint64_t        dx_bytes;
    uint16_t        worker_id;
} stat_msg_t;

typedef struct shared_flags_s {
    rte_atomic32_t  quit;
    uint8_t         paddings[RTE_CACHE_LINE_SIZE - sizeof(rte_atomic32_t)];
} __rte_cache_aligned shared_flags_t;

typedef struct ctx_worker_int_s {
    uint64_t        rate_count;
} ctx_worker_int_t;

typedef struct ctx_worker_s {
    uint16_t                worker_id;
    uint16_t                core_id;
    struct rte_ether_addr   port_in_mac;
    struct rte_ether_addr   port_out_mac;
    struct rte_mempool     *stat_mp;
    struct rte_ring        *stat_ring;
    config_t                config;
} ctx_worker_t;

typedef struct ctx_global_s {
    uint16_t                workers_cnt;
    uint16_t                lcores_cnt;
    int                     sock_id;
    struct rte_ether_addr   port_in_mac;
    struct rte_ether_addr   port_out_mac;
    struct rte_mempool     *pack_pool;
    struct rte_mempool     *stat_pool;
    struct rte_ring        *stat_ring;
} ctx_global_t;

static shared_flags_t *g_shared_flags_a;
int                    g_app_logtype;

#define log_app(level, ...) rte_log(RTE_LOG_ ## level, g_app_logtype, ##__VA_ARGS__)

static void
sigquit_handler(int signo, siginfo_t *info, void *context)
{
    (void) info; (void) context;
    if (signo == SIGINT || signo == SIGTERM || signo == SIGHUP) {
        printf("\nSignal %d received, preparing to exit ...\n", signo);

        unsigned int lcore_id;
        unsigned int lcore_idx = 0;
        RTE_LCORE_FOREACH(lcore_id) {
            rte_atomic32_set(&g_shared_flags_a[lcore_idx++].quit, 1);
        }
    }
}

static int
compare_ipv4(const void *ip4_a, const void *ip4_b)
{
    return memcmp(ip4_a, ip4_b, 4);
}

static int
compare_ipv6(const void *ip6_a, const void *ip6_b)
{
    return memcmp(ip6_a, ip6_b, 16);
}

static void
convert_counters_to_htags(const uint64_t *counters, uint16_t base, char **tags, size_t tagsize, char **labels)
{
    for (int itag = 0; tags[itag]; itag++) {
        uint64_t counter = counters[itag];
        uint64_t remain  = 0;
        uint16_t ibase = 0;
        while ((counter > base) && labels[ibase]) {
            remain = (counter % base) * 100ULL / base;
            counter /= base;
            ibase++;
        }
        snprintf(tags[itag], tagsize, "%4lu.%02lu %s", counter, remain, labels[ibase]);
    }
}

static void
cmdline_show_help(void)
{
    static char *help[] = {
        "Usage: ",
        "    " EXE_NAME " [EAL options] -- [Application options]",
        "Input port, output port lcores should be specified via EAL options",
        "Explore them:",
        "    " EXE_NAME " --help",
        "Application options:",
        "    --help (-h)                : Show this help message",
        "    --work-at-main (-w)        : Do worker job on main lcore (default: off)",

        "    --log-level (-l) <int>     : Level of application logs"
                                        " (allowed range: " TO_STRING(CFG_MINV_LOGLEVEL)
                                        ".." TO_STRING(CFG_MAXV_LOGLEVEL)
                                        ", default: " TO_STRING(CFG_DFLT_LOGLEVEL) ")",
        "                                 (8: debug,  7: info, 6: notice, 5: warning, 4: error"
                                        ", 3: crit, 2: alert, 1: emerg)",

        "    --rate-sz-drop (-d) <int>  : Rate Limit DROP Mark, in packets count"
                                        " (allowed range: " TO_STRING(CFG_MINV_RATE_SZ_DROP)
                                        ".." TO_STRING(CFG_MAXV_RATE_SZ_DROP)
                                        ", default: " TO_STRING(CFG_DFLT_RATE_SZ_DROP) ")",

        "    --rate-sz-reset (-r) <int> : Rate Limit RESET Mark, in packets count"
                                        " (allowed range: " TO_STRING(CFG_MINV_RATE_SZ_RESET)
                                        ".." TO_STRING(CFG_MAXV_RATE_SZ_RESET)
                                        ", default: " TO_STRING(CFG_DFLT_RATE_SZ_RESET) ")",

        "    --rate-ms-reset (-R) <int> : Rate Limit RESET Mark, in milliseconds"
                                        " (allowed range: " TO_STRING(CFG_MINV_RATE_MS_RESET)
                                        ".." TO_STRING(CFG_MAXV_RATE_MS_RESET)
                                        ", default: " TO_STRING(CFG_DFLT_RATE_MS_RESET) ")",

        "    --stat-ms-aggr (-s) <int>  : Statistics Aggregation interval, in milliseconds"
                                        " (allowed range: " TO_STRING(CFG_MINV_STAT_MS_AGGR)
                                        ".." TO_STRING(CFG_MAXV_STAT_MS_AGGR)
                                        ", default: " TO_STRING(CFG_DFLT_STAT_MS_AGGR) ")",

        "    --stat-ms-repo (-S) <int>  : Statistics Report interval, in milliseconds"
                                        " (allowed range: " TO_STRING(CFG_MINV_STAT_MS_REPO)
                                        ".." TO_STRING(CFG_MAXV_STAT_MS_REPO)
                                        ", default: " TO_STRING(CFG_DFLT_STAT_MS_REPO) ")",

        "    --ipv4-filter (-i) <str>   : Filtering list of ipv4 addresses, space-separated"
                                        "; up to " TO_STRING(CFG_MAXV_FILT_IP) " items"
                                        ", default: none",

        "    --ipv6-filter (-I) <str>   : Filtering list of ipv6 addresses, space-separated"
                                        "; up to " TO_STRING(CFG_MAXV_FILT_IP) " items"
                                        ", default: none",
        "", NULL
    };

    for (int iline = 0; help[iline]; iline++) {
        printf("%s\n", help[iline]);
    }
}

static int
cmdline_parse_stou16(char *optval, char *optname, uint16_t *val, const uint16_t minv, const uint16_t maxv)
{
    char *endptr;
    errno = 0;
    unsigned long v = strtoul(optval, &endptr, 10);
    if ((errno == ERANGE) || (*endptr != '\0') || (v < minv) || (v > maxv)) {
        fprintf(stderr, "incorrect %s value: %s (should be unsigned integer in range %u..%u)\n",
            optname, optval, minv, maxv);
        return -1;
    }
    *val = (uint16_t) v;
    return 0;

}

static int
cmdline_parse_ip(const char *optval, char *optname, const int af_family, void *buf_list, uint16_t *ip_cnt)
{
    char *ip_line = strdup(optval);
    if (!ip_line) {
        fprintf(stderr, "memory allocation error\n");
        return -1;
    }
    char *ip_str = strtok(ip_line, " ");

    while (ip_str) {
        if (*ip_cnt >= CFG_MAXV_FILT_IP) {
            fprintf(stderr, "%s: overflow IPv%u array\n", optname, ((af_family == AF_INET) ? 4 : 6));
            break;
        }
        struct in_addr *buf_ip4 = buf_list;
        struct in6_addr *buf_ip6 = buf_list;
        if (inet_pton(af_family, ip_str,
                    ((af_family == AF_INET) ? (void *)&buf_ip4[*ip_cnt] : (void *)&buf_ip6[*ip_cnt])) != 1) {
            fprintf(stderr, "%s: incorrect IPv%u address: %s\n", optname, ((af_family == AF_INET) ? 4 : 6), ip_str);
            break;
        }
        ip_str = strtok(NULL, " ");
        *ip_cnt += 1;
    }
    free(ip_line);
    return ip_str ? -1 : 0; /* ip_str can point to freed memory, still legal to check */
}


static int
cmdline_parse(int argc, char **argv, config_t *config, bool *fl_help)
{
    *config = (config_t) {
        .log_level = CFG_DFLT_LOGLEVEL,
        .rate_sz_drop = CFG_DFLT_RATE_SZ_DROP,
        .rate_sz_reset = CFG_DFLT_RATE_SZ_RESET,
        .rate_ms_reset = CFG_DFLT_RATE_MS_RESET,
        .stat_ms_aggr = CFG_DFLT_STAT_MS_AGGR,
        .stat_ms_repo = CFG_DFLT_STAT_MS_REPO
    };
    int iarg = 1;
    for (; (iarg < argc) && ((strlen(argv[iarg]) != 2) || (strcmp(argv[iarg], "--") != 0)); iarg++);
    if (iarg >= argc - 1) {
        printf("no Application arguments found. Work with default values\n");
        return 0;
    }

    char *shortopts = "hwl:q:d:r:R:s:S:i:I:";
    struct option longopts[] = {
        {"help",            no_argument,       NULL, 'h'},
        {"work-at-main",    no_argument,       NULL, 'w'},
        {"log-level",       required_argument, NULL, 'l'},
        {"rate-sz-drop",    required_argument, NULL, 'd'},
        {"rate-sz-reset",   required_argument, NULL, 'r'},
        {"rate-ms-reset",   required_argument, NULL, 'R'},
        {"stat-ms-aggr",    required_argument, NULL, 's'},
        {"stat-ms-repo",    required_argument, NULL, 'S'},
        {"ipv4-filter",     required_argument, NULL, 'i'},
        {"ipv6-filter",     required_argument, NULL, 'I'},
        {NULL,              0,                 NULL,  0}
    };

    int   opt, optindex;
    while ((opt = getopt_long(argc - iarg, argv + iarg, shortopts, longopts, &optindex)) != -1) {
        switch(opt) {
        case 'h':
            *fl_help = true;
            return 0;
        case 'w':
            config->work_at_main = 1;
            break;
        case 'l':
            if (cmdline_parse_stou16(optarg, "--log-level",
                &config->log_level, CFG_MINV_LOGLEVEL, CFG_MAXV_LOGLEVEL) < 0) {
                return -1;
                }
            break;
        case 'd':
            if (cmdline_parse_stou16(optarg, "--rate-sz-drop",
                    &config->rate_sz_drop, CFG_MINV_RATE_SZ_DROP, CFG_MAXV_RATE_SZ_DROP) < 0) {
                return -1;
            }
            break;
        case 'r':
            if (cmdline_parse_stou16(optarg, "--rate-sz-reset",
                    &config->rate_sz_reset, CFG_MINV_RATE_SZ_RESET, CFG_MAXV_RATE_SZ_RESET) < 0) {
                return -1;
            }
            break;
        case 'R':
            if (cmdline_parse_stou16(optarg, "--rate-ms-reset",
                    &config->rate_ms_reset, CFG_MINV_RATE_MS_RESET, CFG_MAXV_RATE_MS_RESET) < 0) {
                return -1;
            }
            break;
        case 's':
            if (cmdline_parse_stou16(optarg, "--stat-ms-aggr",
                    &config->stat_ms_aggr, CFG_MINV_STAT_MS_AGGR, CFG_MAXV_STAT_MS_AGGR) < 0) {
                return -1;
            }
            break;
        case 'S':
            if (cmdline_parse_stou16(optarg, "--stat-ms-repo",
                    &config->stat_ms_repo, CFG_MINV_STAT_MS_REPO, CFG_MAXV_STAT_MS_REPO) < 0) {
                return -1;
            }
            break;
        case 'i':
            if (cmdline_parse_ip(optarg, "--ipv4-filter",
                    AF_INET, config->filt_ipv4, &config->filt_ipv4_cnt) < 0) {
                return -1;
            }
            break;
        case 'I':
            if (cmdline_parse_ip(optarg, "--ipv6-filter",
                    AF_INET6, (void **)&config->filt_ipv6, &config->filt_ipv6_cnt) < 0) {
                return -1;
            }
            break;
        default :
            fprintf(stderr, "more information: \n");
            fprintf(stderr, "    " EXE_NAME " -- --help\n");
            return -1;
        }
    }

    if (config->stat_ms_repo < config->stat_ms_aggr) {
        fprintf(stderr, "--stat-ms-repo can't be less than --stat-ms-aggr\n");
        return -1;
    }
    /* to be able to do a binary search */
    qsort(&config->filt_ipv4, config->filt_ipv4_cnt, sizeof(config->filt_ipv4[0]), compare_ipv4);
    qsort(&config->filt_ipv6, config->filt_ipv6_cnt, sizeof(config->filt_ipv6[0]), compare_ipv6);

    return 0;
}

static void
cmdline_dbg_print(const config_t *config)
{
    fprintf(stdout, "    work-at-main: %u\n", config->work_at_main);
    fprintf(stdout, "    rate-sz-drop: %u\n", config->rate_sz_drop);
    fprintf(stdout, "    rate-sz-reset: %u\n", config->rate_sz_reset);
    fprintf(stdout, "    rate-ms-reset: %u\n", config->rate_ms_reset);
    fprintf(stdout, "    stat-ms-aggr: %u\n", config->stat_ms_aggr);
    fprintf(stdout, "    stat-ms-repo: %u\n", config->stat_ms_repo);
    fprintf(stdout, "    filt_ipv4_cnt: %u\n", config->filt_ipv4_cnt);
    fprintf(stdout, "    filt_ipv6_cnt: %u\n", config->filt_ipv6_cnt);

    for (int ia = 0; ia < config->filt_ipv4_cnt; ia++) {
        char ip_str[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &config->filt_ipv4[ia], ip_str, INET_ADDRSTRLEN);
        fprintf(stdout, "IPv4 addr: %s\n", ip_str);
    }
    for (int ia = 0; ia < config->filt_ipv6_cnt; ia++) {
        char ip_str[INET6_ADDRSTRLEN];
        inet_ntop(AF_INET6, &config->filt_ipv6[ia], ip_str, INET6_ADDRSTRLEN);
        fprintf(stdout, "IPv6 addr: %s\n", ip_str);
    }
}

static int
initialize_port(const uint16_t port_id, ctx_global_t *ctx)
{
    struct rte_eth_dev_info dev_info;
    if (rte_eth_dev_info_get(port_id, &dev_info) < 0) {
        log_app(ERR, "can't get information about port %u: %s\n", port_id, rte_strerror(rte_errno));
        return -1;
    }
    /* basic configuration */
    static struct rte_eth_conf port_conf = {
        .rxmode = {
            .mtu = RTE_ETHER_MAX_LEN,
            .mq_mode = RTE_ETH_MQ_RX_RSS
        },
        .rx_adv_conf = {
            .rss_conf = {
                .rss_hf = RTE_ETH_RSS_IP | RTE_ETH_RSS_TCP | RTE_ETH_RSS_UDP,
            },
        },
        .txmode = {
            .offloads = RTE_ETH_TX_OFFLOAD_IPV4_CKSUM | RTE_ETH_TX_OFFLOAD_UDP_CKSUM  | RTE_ETH_TX_OFFLOAD_TCP_CKSUM
        },
    };
    port_conf = (struct rte_eth_conf) { 0 };
    if (rte_eth_dev_configure(port_id, ctx->workers_cnt, ctx->workers_cnt, &port_conf) < 0) {
        log_app(ERR, "can't configure port %u: %s\n", port_id, rte_strerror(rte_errno));
        return -1;
    }
    /* RX/TX queues */
    for (uint16_t iworker = 0; (port_id == PORT_IN) && (iworker < ctx->workers_cnt); iworker++) {
        if (rte_eth_rx_queue_setup(port_id, iworker, PKT_BURST_SIZE * 16, ctx->sock_id, NULL, ctx->pack_pool) < 0) {
            log_app(ERR, "can't create RX queue on port %u: %s\n", port_id, rte_strerror(rte_errno));
            return -1;
        }
    }
    for (uint16_t iworker = 0; (port_id == PORT_OUT) && (iworker < ctx->workers_cnt); iworker++) {
        if (rte_eth_tx_queue_setup(port_id, iworker, PKT_BURST_SIZE * 8, ctx->sock_id, NULL) < 0) {
            log_app(ERR, "can't create TX queue on port %u: %s\n", port_id, rte_strerror(rte_errno));
            return -1;
        }
    }

    /* Finalize configuration */
    if (rte_eth_dev_start(port_id) < 0) {
        log_app(ERR, "can't start port %u: %s\n", port_id, rte_strerror(rte_errno));
        return -1;
    }
    if (rte_eth_promiscuous_enable(port_id) < 0) {
        log_app(ERR, "can't move port %u on promiscuous mode: %s\n", port_id, rte_strerror(rte_errno));
        return -1;
    }

    struct rte_ether_addr *mac_addr = (port_id == PORT_IN) ? &ctx->port_in_mac : &ctx->port_out_mac;
    if (rte_eth_macaddr_get(port_id, mac_addr) < 0) {
        log_app(ERR, "can't get mac addr from port %u: %s\n", port_id, rte_strerror(rte_errno));
        return -1;
    }

    return 0;
}

static int
eal_initialize(ctx_global_t *ctx, const config_t *config, const int argc, char **argv)
{
    /* Initialize RTE EAL */
    if (rte_eal_init(argc, argv) < 0) {
        fprintf(stderr, "EAL initialization failed: %s\n", rte_strerror(rte_errno));
        return -1;
    }

    /* Initialize EAL log subsystem */
    if (((g_app_logtype = rte_log_register(EXE_NAME)) <= 0) || (rte_log_set_level(g_app_logtype, config->log_level) < 0)
       ) {
        fprintf(stderr, "EAL log registration or loglevel set failed: %s\n", rte_strerror(rte_errno));
        return -1;
    }

    /* Validate ports */
    if (rte_eth_dev_count_avail() != PORTS_CNT) {
        log_app(ERR, "Need 2 valid ports exactly\n");
        return -1;
    }
    if (rte_eth_dev_socket_id(PORT_IN) != rte_eth_dev_socket_id(PORT_OUT)) {
        log_app(WARNING, "Warning: input and output ports pinned to different sockets; "
                         "cross-socket work mode reduce performance\n");
        ctx->sock_id = SOCKET_ID_ANY;
    } else {
        ctx->sock_id = rte_eth_dev_socket_id(PORT_IN);
    }

    /* Validate lcores */
    ctx->lcores_cnt = (uint16_t) rte_lcore_count();
    ctx->workers_cnt = ctx->lcores_cnt - (config->work_at_main ? 0 : 1);
    if (ctx->workers_cnt == 0) {
        log_app(ERR, "At least one worker is expected. "
                     "Either increase the number of lcores or run with --work-at-main option\n");
        return -1;
    }
    if (ctx->sock_id != SOCKET_ID_ANY) {
        uint16_t lcore_id;
        RTE_LCORE_FOREACH(lcore_id) {
            if ((rte_get_main_lcore() == lcore_id) && !config->work_at_main) {
                /* it is ok if main lcore is on different socket that ports and workers */
                continue;
            }
            if ((int)rte_lcore_to_socket_id(lcore_id) != ctx->sock_id) {
                log_app(WARNING, "Warning: lcore %u is on different socket that your ports. "
                                 "cross-socket work mode reduce performance\n", lcore_id);
                ctx->sock_id = SOCKET_ID_ANY;
                break;
            }
        }
    }

    uint32_t workers_cnt_pow = 1;
    while ((ctx->workers_cnt > workers_cnt_pow) && (workers_cnt_pow < 0xFFFF)) {
        workers_cnt_pow <<= 1;
    }
    /* Initialize Packets Pool */
    ctx->pack_pool = rte_pktmbuf_pool_create(
        "PACK_POOL",
        workers_cnt_pow * PKT_BURST_SIZE * 32 - 1, /* each lcore need: RX/TX queues desc + cache size + spare */
        PKT_BURST_SIZE * 2,                        /* per-lcore cache */
        0,
        RTE_MBUF_DEFAULT_BUF_SIZE,
        ctx->sock_id
    );
    if (!ctx->pack_pool) {
        log_app(ERR, "RTE pool allocation failed: %s\n", rte_strerror(rte_errno));
        return -1;
    }

    if (ctx->lcores_cnt > 1) {
        /* Initialize Stat Messages Pool and Ring, in order Main Core <- Workers communication */
        ctx->stat_pool = rte_mempool_create(
            "STAT_POOL",                              /* name */
            workers_cnt_pow * MSG_BURST_SIZE * 4 - 1, /* num elements */
            sizeof(stat_msg_t),                       /* element size */
            MSG_BURST_SIZE * 2,                       /* per-lcore cache */
            0,                                        /* private data size */
            NULL, NULL,                               /* obj_init, obj_init_arg */
            NULL, NULL,                               /* obj_init (per-lcore), arg */
            ctx->sock_id,                             /* socket id */
            0                                         /* flags, default is MP/SC safe */
        );

        if (!ctx->stat_pool) {
            log_app(ERR, "RTE mempool allocation failed: %s\n", rte_strerror(rte_errno));
            return -1;
        }

        ctx->stat_ring = rte_ring_create(
            "STAT_RING",
            workers_cnt_pow * MSG_BURST_SIZE * 4,
            ctx->sock_id,
            RING_F_SC_DEQ
        );
        if (!ctx->stat_ring) {
            log_app(ERR, "RTE ring allocation failed: %s\n", rte_strerror(rte_errno));
            return -1;
        }
    }

    /* Initialize ports */
    if ((initialize_port(PORT_IN, ctx) < 0) || (initialize_port(PORT_OUT, ctx) < 0)) {
        return -1;
    }
    log_app(INFO, "EAL initialization complete\n");

    /* Setup quit signals processing */
    g_shared_flags_a = rte_zmalloc(NULL, sizeof(shared_flags_t) * ctx->lcores_cnt, RTE_CACHE_LINE_SIZE);
    if (!g_shared_flags_a){
        log_app(ERR, "RTE memory allocation failed: %s\n", rte_strerror(rte_errno));
        return -1;
    }
    struct sigaction sa = {.sa_sigaction = sigquit_handler, .sa_flags = SA_SIGINFO};
    sigemptyset(&sa.sa_mask);
    sigaddset(&sa.sa_mask, SIGINT);
    sigaddset(&sa.sa_mask, SIGTERM);
    sigaddset(&sa.sa_mask, SIGHUP);

    if ((sigaction(SIGINT, &sa, NULL) < 0) ||
        (sigaction(SIGTERM, &sa, NULL) < 0) ||
        (sigaction(SIGHUP, &sa, NULL) < 0)
        ) {
        log_app(ERR, "\nCan't setup quit signals handlers: %s\n", strerror(errno));
        return -1;
    }
    log_app(INFO, "SIGINT / SIGTERM / SIGHUP signals are awaiting to quit\n");

    return 0;
}

static void
eal_cleanup(const ctx_global_t *ctx)
{
    printf("Cleaning up EAL ...\n");
    for (int port = 0; port < PORTS_CNT; port++) {
        rte_eth_dev_stop(port);
        rte_eth_dev_close(port);
    }
    rte_ring_free(ctx->stat_ring);
    rte_mempool_free(ctx->stat_pool);
    rte_mempool_free(ctx->pack_pool);
    rte_free(g_shared_flags_a);
    rte_eal_cleanup();

    printf("EAL cleanup complete\n");
}

static int
pkt_process(const ctx_worker_t *ctx, const struct rte_mbuf *pkt)
{
    /* L2/L3 headers should fit within the first data segment */
    if (unlikely(rte_pktmbuf_data_len(pkt) < sizeof(struct rte_ether_hdr))) {
        log_app(DEBUG, "worker %u: malformed ETH header\n", ctx->worker_id);
        return -1;
    }
    struct rte_ether_hdr *eth_hdr = rte_pktmbuf_mtod(pkt, struct rte_ether_hdr *);
    uint16_t ether_type = rte_be_to_cpu_16(eth_hdr->ether_type);
    size_t   offset = sizeof(struct rte_ether_hdr);

    if (ether_type == RTE_ETHER_TYPE_VLAN) {
        /* Passthrough VLAN */
        if (unlikely(rte_pktmbuf_data_len(pkt) < (offset + sizeof(struct rte_vlan_hdr)))) {
            log_app(DEBUG, "worker %u: malformed VLAN header\n", ctx->worker_id);
            return -1;
        }
        struct rte_vlan_hdr *vlan_hdr = rte_pktmbuf_mtod_offset(pkt, struct rte_vlan_hdr *, offset);
        ether_type = rte_be_to_cpu_16(vlan_hdr->eth_proto);
        offset += sizeof(struct rte_vlan_hdr);
    }

    switch (ether_type) {
        case RTE_ETHER_TYPE_IPV4:
            {
                if (unlikely(rte_pktmbuf_data_len(pkt) < (offset + sizeof(struct rte_ipv4_hdr)))) {
                    log_app(DEBUG, "worker %u: malformed IPV4 header\n", ctx->worker_id);
                    return -1;
                }
                struct rte_ipv4_hdr *ipv4_hdr = rte_pktmbuf_mtod_offset(pkt, struct rte_ipv4_hdr *, offset);
                if (unlikely(ipv4_hdr->version != 4)) {
                    log_app(DEBUG, "worker %u: unexpected IPV4 version\n", ctx->worker_id);
                    return -1;
                }
                /* source ipv4 filtering */
                if (ctx->config.filt_ipv4_cnt &&
                    bsearch(
                        &ipv4_hdr->src_addr,
                        ctx->config.filt_ipv4,
                        ctx->config.filt_ipv4_cnt,
                        sizeof(ctx->config.filt_ipv4[0]),
                        compare_ipv4) != NULL) {
                    return -1;
                }
            }
            break;
        case RTE_ETHER_TYPE_IPV6:
            {
                if (unlikely(rte_pktmbuf_data_len(pkt) < (offset + sizeof(struct rte_ipv6_hdr)))) {
                    log_app(DEBUG, "worker %u: malformed IPV6 header\n", ctx->worker_id);
                    return -1;
                }
                struct rte_ipv6_hdr *ipv6_hdr = rte_pktmbuf_mtod_offset(pkt, struct rte_ipv6_hdr *, offset);
                uint32_t ver_tc_flow = rte_be_to_cpu_32(ipv6_hdr->vtc_flow);
                if (unlikely(((ver_tc_flow >> 28) & 0x0F) != 6)) {
                    log_app(DEBUG, "worker %u: unexpected IPV6 version\n", ctx->worker_id);
                    return -1;
                }
                /* source ipv6 filtering */
                if (ctx->config.filt_ipv6_cnt &&
                    (bsearch(
                        &ipv6_hdr->src_addr,
                        ctx->config.filt_ipv6,
                        ctx->config.filt_ipv6_cnt,
                        sizeof(ctx->config.filt_ipv6[0]),
                        compare_ipv6) != NULL)) {
                    return -1;
                }
            }
            break;
        default:
            /* non-ip packet */
            return -1;
    }

    /* We don't implement any L2/L3 Switch logic, so keep MAC untouched
     *
     * rte_ether_addr_copy(&ctx->port_out_mac, &eth_hdr->src_addr)
     */
    return 0;
}

static uint16_t
pkt_burst_process(const ctx_worker_t *ctx, ctx_worker_int_t *ctx_int, stat_msg_t *stat)
{
    struct rte_mbuf *rx_bufs[PKT_BURST_SIZE];
    struct rte_mbuf *tx_bufs[PKT_BURST_SIZE];
    uint16_t nb_rx = rte_eth_rx_burst(PORT_IN, ctx->worker_id, rx_bufs, PKT_BURST_SIZE);
    uint16_t nb_tx = 0;
    if (nb_rx > 0) {
        const uint16_t nb_prefetch = 4;
        for (uint16_t i = 0; (i < nb_prefetch) && (i < nb_rx); i++) {
            rte_prefetch0(rte_pktmbuf_mtod(rx_bufs[i], void *));
        }

        for (uint16_t i = 0; i < nb_rx; i++) {
            if (i + nb_prefetch < nb_rx) {
                rte_prefetch0(rte_pktmbuf_mtod(rx_bufs[i + nb_prefetch], void *));
            }

            stat->rx_packets++;
            stat->rx_bytes += rte_pktmbuf_pkt_len(rx_bufs[i]);

            uint16_t mr_drop = (pkt_process(ctx, rx_bufs[i]) < 0);

            /* rate limit */
            if (!mr_drop && ctx->config.rate_sz_drop) {
                ctx_int->rate_count++;
                if (ctx_int->rate_count >= ctx->config.rate_sz_drop) {
                    mr_drop = 1;
                }
                if (ctx->config.rate_sz_reset) {
                    ctx_int->rate_count %= ctx->config.rate_sz_reset;
                }
            }
            if (mr_drop) {
                stat->dx_packets++;
                stat->dx_bytes += rte_pktmbuf_pkt_len(rx_bufs[i]);
                rte_pktmbuf_free(rx_bufs[i]);
            } else {
                /* prepare to transmit */
                stat->tx_packets++;
                stat->tx_bytes += rte_pktmbuf_pkt_len(rx_bufs[i]);
                tx_bufs[nb_tx++] = rx_bufs[i];
            }
        }
    }
    if (nb_tx > 0) {
        uint16_t nb_tx_real = rte_eth_tx_burst(PORT_OUT, ctx->worker_id, tx_bufs, nb_tx);
        for (uint16_t i = nb_tx_real; i < nb_tx; i++) {
            stat->tx_packets--;
            stat->tx_bytes -= rte_pktmbuf_pkt_len(tx_bufs[i]);
            stat->dx_packets++;
            stat->dx_bytes += rte_pktmbuf_pkt_len(tx_bufs[i]);
            rte_pktmbuf_free(tx_bufs[i]);
        }
        log_app(DEBUG, "worker %u: %u packets processed\n", ctx->worker_id, nb_rx);
    }

    return nb_rx;
}

static int
worker_main(void *pctx)
{
    ctx_worker_t     ctx = *(ctx_worker_t *)pctx;
    ctx_worker_int_t ctx_int = {0};
    stat_msg_t       stat_acc = { .worker_id = ctx.worker_id };
    uint64_t         stat_acc_tm = rte_get_timer_cycles();
    uint64_t         rate_reset_tm = stat_acc_tm;
    const uint64_t   timer_hz = rte_get_timer_hz();
    shared_flags_t  *shared_flags = &g_shared_flags_a[ctx.worker_id];
    rte_free(pctx);

    log_app(INFO, "worker %u at lcore %u start ... \n", ctx.worker_id, ctx.core_id);

    while (!rte_atomic32_read(&shared_flags->quit)) {
        uint16_t np_rx = pkt_burst_process(&ctx, &ctx_int, &stat_acc);
        uint64_t tm_now = rte_get_timer_cycles();

        /* rate limit control */
        if (ctx.config.rate_ms_reset && ((tm_now - rate_reset_tm) * 1000 / timer_hz >= ctx.config.rate_ms_reset)) {
            ctx_int.rate_count = 0;
            rate_reset_tm = tm_now;
        }

        /* send the stat message to main lcore */
        if ((tm_now - stat_acc_tm) * 1000 / timer_hz >= ctx.config.stat_ms_aggr) {
            stat_msg_t *stat_msg;
            if (rte_mempool_get(ctx.stat_mp, (void**)&stat_msg) == 0) {
                *stat_msg = stat_acc;
                if (rte_ring_enqueue(ctx.stat_ring, stat_msg) == 0) {
                    stat_acc = (stat_msg_t) { .worker_id = ctx.worker_id };
                    stat_acc_tm = tm_now;
                } else {
                    rte_mempool_put(ctx.stat_mp, stat_msg);
                    log_app(ERR, "worker %u, lcore %u: can't enqueue stat message\n",
                        ctx.worker_id, ctx.core_id);
                }
            } else {
                log_app(ERR, "worker %u, lcore %u: can't get stat message from pool\n",
                    ctx.worker_id, ctx.core_id);
            }
        }

        if (np_rx == 0) {
            rte_pause();
        }
    }

    return 0;
}

int main(const int argc, char *argv[])
{
    config_t config = {0};
    ctx_global_t ctx_global = {0};

    /* Parse application arguments */
    bool fl_help = false;
    if ((cmdline_parse(argc, argv, &config, &fl_help)) < 0) {
        return -1;
    }
    if (config.log_level >= RTE_LOG_DEBUG) {
        cmdline_dbg_print(&config);
    }
    if (fl_help) {
        cmdline_show_help();
        return 0;
    }

    /* Initialize EAL */
    if (eal_initialize(&ctx_global, &config, argc, argv) < 0) {
        eal_cleanup(&ctx_global);
        return -1;
    }

    /* Spawn workers */
    unsigned int worker_id = 0;
    unsigned int lcore_id;
    RTE_LCORE_FOREACH_WORKER(lcore_id) {
        ctx_worker_t *worker_ctx = rte_zmalloc(NULL, sizeof(ctx_worker_t), 0);
        if (!worker_ctx) {
            log_app(ERR, "RTE Memory allocation failed: %s\n", rte_strerror(rte_errno));
            kill(getpid(), SIGTERM);
            break;
        }
        *worker_ctx = (ctx_worker_t) {
            .worker_id = worker_id,
            .core_id = lcore_id,
            .port_in_mac = ctx_global.port_in_mac,
            .port_out_mac = ctx_global.port_out_mac,
            .stat_mp = ctx_global.stat_pool,
            .stat_ring = ctx_global.stat_ring,
            .config = config,
        };
        if (rte_eal_remote_launch(worker_main, worker_ctx, lcore_id) < 0) {
            log_app(ERR, "RTE EAL Remote launch failed:: %s\n", rte_strerror(rte_errno));
            kill(getpid(), SIGTERM);
            break;
        }
        worker_id++;
    }

    /* Main lcore processing */
    shared_flags_t  *shared_flags = &g_shared_flags_a[worker_id];
    ctx_worker_t     wctx = {0};
    ctx_worker_int_t wctx_int = {0};
    uint16_t         wnp_rx = 0;
    if (config.work_at_main) {
        wctx = (ctx_worker_t) {
            .worker_id = worker_id,
            .core_id = rte_get_main_lcore(),
            .port_in_mac = ctx_global.port_in_mac,
            .port_out_mac = ctx_global.port_out_mac,
            .stat_mp = ctx_global.stat_pool,
            .stat_ring = ctx_global.stat_ring,
            .config = config,
        };
        log_app(ERR, "worker %u at main lcore %u start ... \n", wctx.worker_id, wctx.core_id);
    }

    stat_msg_t stat_aggr = {0}, stat_aggr_prev = {0};
    uint64_t   stat_report_tm = rte_get_timer_cycles();
    uint64_t   rate_reset_tm = stat_report_tm;
    uint64_t   timer_hz = rte_get_timer_hz();
    while (!rte_atomic32_read(&shared_flags->quit)) {
        /* aggregate statistics from workers on other lcores */
        if (ctx_global.lcores_cnt > 1) {
            stat_msg_t *msgs[MSG_BURST_SIZE];
            uint32_t    msgs_avail = 0;
            uint32_t    msgs_received = rte_ring_dequeue_burst(
                ctx_global.stat_ring, (void**)msgs, MSG_BURST_SIZE, &msgs_avail);
            for (size_t imsg = 0; imsg < msgs_received; imsg++) {
                stat_aggr.rx_packets += msgs[imsg]->rx_packets;
                stat_aggr.rx_bytes += msgs[imsg]->rx_bytes;
                stat_aggr.tx_packets += msgs[imsg]->tx_packets;
                stat_aggr.tx_bytes += msgs[imsg]->tx_bytes;
                stat_aggr.dx_packets += msgs[imsg]->dx_packets;
                stat_aggr.dx_bytes += msgs[imsg]->dx_bytes;

                rte_mempool_put(ctx_global.stat_pool, msgs[imsg]);
            }
            if (msgs_avail) {
                /* Timely processing of workers' messages is more important than other tasks */
                continue;
            }
        }

        /* do the worker job */
        if (config.work_at_main) {
            /* it is safe to accumulate directly to main counters */
            wnp_rx = pkt_burst_process(&wctx, &wctx_int, &stat_aggr);
            /* rate limit control */
            uint64_t tm_now = rte_get_timer_cycles();
            if (config.rate_ms_reset && ((tm_now - rate_reset_tm) * 1000 / timer_hz >= config.rate_ms_reset)) {
                wctx_int.rate_count = 0;
                rate_reset_tm = tm_now;
            }
        }

        /* interactive statistic bar */
        uint64_t tm_now = rte_get_timer_cycles();
        if ((tm_now - stat_report_tm) * 1000 / timer_hz >= config.stat_ms_repo) {
            static uint64_t repo_count;
            if (!repo_count) {
                printf("Aggregation statistic every %u ms interval\n", config.stat_ms_repo);
                printf("\n\n\n\n\n");
            }
            repo_count++;

            /* Prepare human-readable tags */
            const uint16_t tag_sz = 11; // tag format: "xxxx.xx XX\0"
            char  tg_RXp[tag_sz], tg_RXp_int[tag_sz], tg_TXp[tag_sz], tg_TXp_int[tag_sz], tg_DXp[tag_sz];
            char  tg_RXb[tag_sz], tg_RXb_int[tag_sz], tg_TXb[tag_sz], tg_TXb_int[tag_sz], tg_DXb[tag_sz];

            convert_counters_to_htags(
                (uint64_t []) {stat_aggr.rx_packets - stat_aggr_prev.rx_packets,
                               stat_aggr.rx_packets,
                               stat_aggr.tx_packets - stat_aggr_prev.tx_packets,
                               stat_aggr.tx_packets,
                               stat_aggr.dx_packets
                              },
                1000,
                (char* []){tg_RXp_int, tg_RXp, tg_TXp_int, tg_TXp, tg_DXp, NULL},
                tag_sz,
                (char* []){" P", "KP", "MP", "GP", "TP", "PP", "EP", NULL});

            convert_counters_to_htags(
                (uint64_t []) {stat_aggr.rx_bytes - stat_aggr_prev.rx_bytes,
                               stat_aggr.rx_bytes,
                               stat_aggr.tx_bytes - stat_aggr_prev.tx_bytes,
                               stat_aggr.tx_bytes,
                               stat_aggr.dx_bytes
                              },
                1024,
                (char* []){tg_RXb_int, tg_RXb, tg_TXb_int, tg_TXb, tg_DXb, NULL},
                tag_sz,
                (char* []){" B", "KB", "MB", "GB", "TB", "PB", "EB", NULL});

            /* Write out stat info  */
            printf("\033[5A\r"
                   "\033[K   past interval RX: %16lu packets (%10s), %20lu bytes (%10s)\n"
                   "\033[K   past interval TX: %16lu packets (%10s), %20lu bytes (%10s)\n"
                   "\033[K           total RX: %16lu packets (%10s), %20lu bytes (%10s)\n"
                   "\033[K           total TX: %16lu packets (%10s), %20lu bytes (%10s)\n"
                   "\033[K           total DX: %16lu packets (%10s), %20lu bytes (%10s)\n"
                   "\033[K   press Ctrl-c to quit",
                    stat_aggr.rx_packets - stat_aggr_prev.rx_packets, tg_RXp_int,
                    stat_aggr.rx_bytes   - stat_aggr_prev.rx_bytes,   tg_RXb_int,
                    stat_aggr.tx_packets - stat_aggr_prev.tx_packets, tg_TXp_int,
                    stat_aggr.tx_bytes   - stat_aggr_prev.tx_bytes,   tg_TXb_int,
                    stat_aggr.rx_packets, tg_RXp, stat_aggr.rx_bytes, tg_RXb,
                    stat_aggr.tx_packets, tg_TXp, stat_aggr.tx_bytes, tg_TXb,
                    stat_aggr.dx_packets, tg_DXp, stat_aggr.dx_bytes, tg_DXb);
            fflush(stdout);
            stat_aggr_prev = stat_aggr;
            stat_report_tm = tm_now;

        } else if (wnp_rx == 0) {
            rte_pause();
        }
    }

    /* Waiting for other lcores */
    RTE_LCORE_FOREACH_WORKER(lcore_id) {
        rte_eal_wait_lcore(lcore_id);
    }

    eal_cleanup(&ctx_global);

    return 0;
}
