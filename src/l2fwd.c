#include <locale.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <unistd.h>
#include <netinet/in.h>

#include <rte_atomic.h>
#include <rte_eal.h>
#include <rte_ether.h>
#include <rte_ethdev.h>
#include <rte_malloc.h>
#include <rte_mbuf.h>
#include <rte_mempool.h>
#include <rte_lcore.h>

#define PKT_BURST_SIZE  64
#define MSG_BURST_SIZE  64
#define FLT_ADDRA_SIZE 128
#define PORT_IN          0
#define PORT_OUT         1
#define PORTS_CNT        2

typedef struct config_s {
    bool            work_at_main;
    uint16_t        rate_sz_drop;
    uint16_t        rate_sz_reset;
    uint16_t        rate_ms_reset;
    uint16_t        state_ms_aggr;
    uint16_t        state_ms_report;
    uint16_t        filt_ipv4_cnt;
    uint16_t        filt_ipv6_cnt;
    struct in_addr  filt_ipv4[FLT_ADDRA_SIZE];
    struct in6_addr filt_ipv6[FLT_ADDRA_SIZE];
} config_t;

typedef struct stats_msg_s {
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
    uint16_t        rate_count;
} ctx_worker_int_t;

typedef struct ctx_worker_s {
    uint16_t                worker_id;
    uint16_t                lcore_id;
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

void sigquit_handler(int signo, siginfo_t *info, void *context)
{
    (void) info; (void) context;
    if (signo == SIGINT || signo == SIGTERM || signo == SIGHUP) {
        printf("\nSignal %d received, preparing to exit...\n", signo);

        unsigned int lcore_id;
        unsigned int lcore_idx = 0;
        RTE_LCORE_FOREACH(lcore_id) {
            rte_atomic32_set(&g_shared_flags_a[lcore_idx++].quit, 1);
        }
    }
}

int compare_ipv4(const void *ip4_a, const void *ip4_b)
{
    return memcmp(ip4_a, ip4_b, 4);
}

int compare_ipv6(const void *ip6_a, const void *ip6_b)
{
    return memcmp(ip6_a, ip6_b, 16);
}

int initialize_aargs(config_t *config, int argc, char **argv)
{
    *config = (config_t) {
        .rate_ms_reset = 10,
        .state_ms_aggr = 10,
        .state_ms_report = 1000
    };
    config->work_at_main = 1;
    (void) argc; (void) argv;

    const char *ip_strings[] = {
        "1.2.3.4", "4.3.2.1", "2.3.4.1", "1.4.3.2", "2.4.3.1", "3.4.3.2", "4.4.3.1", "3.3.4.2", NULL
    };
    const char *ip6_strings[] = {
        "2001:db8:85a3::8a2e:370:7334",
        "2001:db8:1234:5678:9abc:def0:1234:5678",
        "2001:4860:4860::8888",
        "2001:4860:4860:0000:0000:0000:0000:8888",
        "2001:0db8:1234:5678:9abc:def0:1234:5678",
        "2001:0db8:85a3:0000:0000:8a2e:0370:7334",
        "2001:db8:1234:5678::1",
        "2001:db8:1234:5678::a",
        "2001:db8:1234:5677::1",
        "2001:db8:1234:5679::1",
        "fe80::1",
        "::1",
        "2001:db8:1234:5678::2",
        "fd00:1234:5678::1",
        NULL
    };

    for (int ia = 0; ip_strings[ia] && (config->filt_ipv4_cnt < FLT_ADDRA_SIZE); ia++) {
        if (inet_pton(AF_INET, ip_strings[ia], &config->filt_ipv4[config->filt_ipv4_cnt]) != 1) {
            fprintf(stderr, "incorrect IPv4 address%s\n", ip_strings[ia]);
        } else {
            config->filt_ipv4_cnt++;
        }
    }
    for (int ia = 0; ip6_strings[ia] && (config->filt_ipv6_cnt < FLT_ADDRA_SIZE); ia++) {
        if (inet_pton(AF_INET6, ip6_strings[ia], &config->filt_ipv6[config->filt_ipv6_cnt]) != 1) {
            fprintf(stderr, "incorrect IPv6 address%s\n", ip6_strings[ia]);
        } else {
            config->filt_ipv6_cnt++;
        }
    }
    qsort(&config->filt_ipv4, config->filt_ipv4_cnt, sizeof(config->filt_ipv4[0]), compare_ipv4);
    qsort(&config->filt_ipv6, config->filt_ipv6_cnt, sizeof(config->filt_ipv6[0]), compare_ipv6);

    for (int ia = 0; ia < config->filt_ipv4_cnt; ia++) {
        char ip_str[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &config->filt_ipv4[ia], ip_str, INET_ADDRSTRLEN);
        printf("IPv4 addr: %s\n", ip_str);
    }
    for (int ia = 0; ia < config->filt_ipv6_cnt; ia++) {
        char ip_str[INET6_ADDRSTRLEN];
        inet_ntop(AF_INET6, &config->filt_ipv6[ia], ip_str, INET6_ADDRSTRLEN);
        printf("IPv6 addr: %s\n", ip_str);
    }

    return 0;
}

int initialize_port(uint16_t port_id, ctx_global_t *ctx)
{
    struct rte_eth_dev_info dev_info;
    if (rte_eth_dev_info_get(port_id, &dev_info) < 0) {
        fprintf(stderr, "can't get information about port %u: %s\n", port_id, rte_strerror(rte_errno));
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
        fprintf(stderr, "can't configure port %u: %s\n", port_id, rte_strerror(rte_errno));
        return -1;
    }
    // TODO: custom queue config ?
    for (uint16_t iworker = 0; (port_id == PORT_IN) && (iworker < ctx->workers_cnt); iworker++) {
        if (rte_eth_rx_queue_setup(port_id, iworker, 128, ctx->sock_id, NULL, ctx->pack_pool) < 0) {
            fprintf(stderr, "can't create RX queue on port %u: %s\n", port_id, rte_strerror(rte_errno));
            return -1;
        }
    }
    for (uint16_t iworker = 0; (port_id == PORT_OUT) && (iworker < ctx->workers_cnt); iworker++) {
        if (rte_eth_tx_queue_setup(port_id, iworker, 256, ctx->sock_id, NULL) < 0) {
            fprintf(stderr, "can't create TX queue on port %u: %s\n", port_id, rte_strerror(rte_errno));
            return -1;
        }
    }

    /* Finalize configuration */
    if (rte_eth_dev_start(port_id) < 0) {
        fprintf(stderr, "can't start port %u: %s\n", port_id, rte_strerror(rte_errno));
        return -1;
    }
    if (rte_eth_promiscuous_enable(port_id) < 0) {
        fprintf(stderr, "can't move port %u on promiscuous mode: %s\n", port_id, rte_strerror(rte_errno));
        return -1;
    }

    struct rte_ether_addr *mac_addr = (port_id == PORT_IN) ? &ctx->port_in_mac : &ctx->port_out_mac;
    if (rte_eth_macaddr_get(port_id, mac_addr) < 0) {
        fprintf(stderr, "can't get mac addr from port %u: %s\n", port_id, rte_strerror(rte_errno));
        return -1;
    }

    return 0;
}

int initialize(ctx_global_t *ctx, config_t *config, int argc, char **argv)
{
    int ret = 0;

    /* RTE EAL Init */
    if ((ret = rte_eal_init(argc, argv)) < 0) {
        fprintf(stderr, "EAL initialization failed: %s\n", rte_strerror(rte_errno));
        return -1;
    }

    /* Parse application arguments */
    argc -= ret;
    argv += ret;
    if ((ret = initialize_aargs(config, argc, argv)) < 0) {
        return -1;
    }

    /* Validate ports */
    if (rte_eth_dev_count_avail() != PORTS_CNT) {
        fprintf(stderr, "Need 2 valid ports exactly\n");
        return -1;
    }
    if (rte_eth_dev_socket_id(PORT_IN) != rte_eth_dev_socket_id(PORT_OUT)) {
        fprintf(stdout, "Warning: input and output ports pinned to different sockets; "
                        "cross-socket work mode reduce performance\n");
        ctx->sock_id = SOCKET_ID_ANY;
    } else {
        ctx->sock_id = rte_eth_dev_socket_id(PORT_IN);
    }

    /* Validate lcores */
    ctx->lcores_cnt = (uint16_t) rte_lcore_count();
    ctx->workers_cnt = ctx->lcores_cnt - (config->work_at_main ? 0 : 1);
    if (ctx->workers_cnt == 0) {
        fprintf(stderr, "At least one worker is expected. "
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
                fprintf(stdout, "Warning: lcore %u is on different socket that your ports. "
                                "cross-socket work mode reduce performance\n", lcore_id);
                ctx->sock_id = SOCKET_ID_ANY;
                break;
            }
        }
    }

    /* Initialize Packets Pool */
    ctx->pack_pool = rte_pktmbuf_pool_create(
        "PACK_POOL",
        ctx->workers_cnt * 4096,  /* total elements  */
        256,                      /* per-lcore cache */
        0,
        RTE_MBUF_DEFAULT_BUF_SIZE,
        ctx->sock_id
    );
    if (!ctx->pack_pool) {
        fprintf(stderr, "RTE pool allocation failed: %s\n", rte_strerror(rte_errno));
        return -1;
    }

    if (ctx->lcores_cnt > 1) {
        /* Initialize Stat Messages Pool and Ring, in order Main Core <- Workers communication */
        ctx->stat_pool = rte_mempool_create(
            "STAT_POOL",        /* name */
            1024,               /* num elements */
            sizeof(stat_msg_t), /* element size */
            256,                /* per-lcore cache */
            0,                  /* private data size */
            NULL, NULL,         /* obj_init, obj_init_arg */
            NULL, NULL,         /* obj_init (per-lcore), arg */
            ctx->sock_id,       /* socket id */
            0                   /* flags, default is MP/SC safe */
        );

        if (!ctx->stat_pool) {
            fprintf(stderr, "RTE mempool allocation failed: %s\n", rte_strerror(rte_errno));
            return -1;
        }

        ctx->stat_ring = rte_ring_create(
            "STAT_RING",
            1024,
            ctx->sock_id,
            RING_F_SC_DEQ
        );
        if (!ctx->stat_ring) {
            fprintf(stderr, "RTE ring allocation failed: %s\n", rte_strerror(rte_errno));
            return -1;
        }
    }

    /* Initialize ports */
    if ((initialize_port(PORT_IN, ctx) < 0) || (initialize_port(PORT_OUT, ctx) < 0)) {
        return -1;
    }
    printf("EAL initialization complete\n");

    /* Setup quit signals processing */
    g_shared_flags_a = rte_zmalloc(NULL, sizeof(shared_flags_t) * ctx->lcores_cnt, RTE_CACHE_LINE_SIZE);
    if (!g_shared_flags_a){
        fprintf(stderr, "RTE memory allocation failed: %s\n", rte_strerror(rte_errno));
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
        fprintf(stderr, "\nCan't setup quit signals handlers: %s\n", strerror(errno));
        return -1;
    }
    printf("SIGINT / SIGTERM / SIGHUP signals are awaiting to exit\n");

    return 0;
}

void cleanup(const ctx_global_t *ctx)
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

int pkt_process(ctx_worker_t *ctx, struct rte_mbuf *pkt)
{
    // TODO: consider unlikely()
    // TODO: proper IP headers validation

    /* Assume that we have L2/L3 headers places in the first data segment */
    if (rte_pktmbuf_data_len(pkt) < sizeof(struct rte_ether_hdr)) {
        return -1;
    }
    struct rte_ether_hdr *eth_hdr = rte_pktmbuf_mtod(pkt, struct rte_ether_hdr *);
    uint16_t ether_type = rte_be_to_cpu_16(eth_hdr->ether_type);
    size_t   offset = sizeof(struct rte_ether_hdr);

    if (ether_type == RTE_ETHER_TYPE_VLAN) {
        /* Passthrough VLAN */
        if (rte_pktmbuf_data_len(pkt) < (offset + sizeof(struct rte_vlan_hdr))) {
            return -1;
        }
        struct rte_vlan_hdr *vlan_hdr = rte_pktmbuf_mtod_offset(pkt, struct rte_vlan_hdr *, offset);
        ether_type = rte_be_to_cpu_16(vlan_hdr->eth_proto);
        offset += sizeof(struct rte_vlan_hdr);
    }

    switch (ether_type) {
        case RTE_ETHER_TYPE_IPV4:
            {
                if (rte_pktmbuf_data_len(pkt) < (offset + sizeof(struct rte_ipv4_hdr))) {
                    return -1;
                }
                // TODO: should we check this ?
                struct rte_ipv4_hdr *ipv4_hdr = rte_pktmbuf_mtod_offset(pkt, struct rte_ipv4_hdr *, offset);
                if (ipv4_hdr->version_ihl != 0x45) {
                    return -1;
                }
                /* source ipv4 filtration */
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
                if (rte_pktmbuf_data_len(pkt) < (offset + sizeof(struct rte_ipv6_hdr))) {
                    return -1;
                }
                // TODO: should we check this ?
                struct rte_ipv6_hdr *ipv6_hdr = rte_pktmbuf_mtod_offset(pkt, struct rte_ipv6_hdr *, offset);
                if (ipv6_hdr->payload_len != htons(rte_pktmbuf_pkt_len(pkt) - offset)) {
                    return -1;
                }
                /* source ipv6 filtration */
                if (ctx->config.filt_ipv6_cnt &&
                    bsearch(
                        &ipv6_hdr->src_addr,
                        ctx->config.filt_ipv6,
                        ctx->config.filt_ipv6_cnt,
                        sizeof(ctx->config.filt_ipv6[0]),
                        compare_ipv6) != NULL) {
                    return -1;
                }
            }
            break;
        default:
            /* non-ip packet */
            return -1;
    }

    /* modify Packet Source MAC to Output Port MAC */
    // TODO: check/explain this
    if (rte_is_same_ether_addr(&ctx->port_in_mac, &eth_hdr->dst_addr)) {
        rte_ether_addr_copy(&ctx->port_out_mac, &eth_hdr->src_addr);
    }

    return 0;
}

uint16_t pkt_burst_process(ctx_worker_t *ctx, ctx_worker_int_t *ctx_int, stat_msg_t *stat)
{
    (void) ctx_int; (void) stat;
    struct rte_mbuf *rx_bufs[PKT_BURST_SIZE];
    struct rte_mbuf *tx_bufs[PKT_BURST_SIZE];

    uint16_t nb_rx = rte_eth_rx_burst(PORT_IN, ctx->worker_id, rx_bufs, PKT_BURST_SIZE);
    uint16_t nb_tx = 0;
    if (nb_rx > 0) {
        for (uint16_t i = 0; i < nb_rx; i++) {
            stat->rx_packets++;
            stat->rx_bytes += rte_pktmbuf_pkt_len(rx_bufs[i]);

            uint16_t mr_drop = (pkt_process(ctx, rx_bufs[i]) < 0);

            /* rate limit */
            if (!mr_drop && ctx->config.rate_sz_drop) {
                if (ctx->config.rate_sz_drop > ctx_int->rate_count) {
                    ctx_int->rate_count++;
                } else {
                    mr_drop = 1;
                }
                if (ctx->config.rate_sz_reset && (ctx->config.rate_sz_reset <= ctx_int->rate_count)) {
                    ctx_int->rate_count = 0;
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
    }
    return nb_rx;
}

int worker_main(void *pctx)
{
    ctx_worker_t     ctx = *(ctx_worker_t *)pctx;
    ctx_worker_int_t ctx_int = {0};
    stat_msg_t       stat_acc = { .worker_id = ctx.worker_id };
    uint64_t         stat_acc_tm = rte_get_timer_cycles();
    uint64_t         rate_reset_tm = stat_acc_tm;
    uint64_t         timer_hz = rte_get_timer_hz();
    shared_flags_t  *shared_flags = &g_shared_flags_a[ctx.worker_id];
    rte_free(pctx);

    printf("worker %u at lcore %u start ... \n", ctx.worker_id, ctx.lcore_id);

    while (!rte_atomic32_read(&shared_flags->quit)) {
        uint16_t np_rx = pkt_burst_process(&ctx, &ctx_int, &stat_acc);
        uint64_t tm_now = rte_get_timer_cycles();

        /* rate limit control */
        if (ctx.config.rate_ms_reset && ((tm_now - rate_reset_tm) * 1000 / timer_hz >= ctx.config.rate_ms_reset)) {
            ctx_int.rate_count = 0;
            rate_reset_tm = tm_now;
        }

        /* send the stat message to main lcore */
        if ((tm_now - stat_acc_tm) * 1000 / timer_hz >= ctx.config.state_ms_aggr) {
            stat_msg_t *stat_msg;
            if (rte_mempool_get(ctx.stat_mp, (void**)&stat_msg) == 0) {
                *stat_msg = stat_acc;
                if (rte_ring_enqueue(ctx.stat_ring, stat_msg) == 0) {
                    stat_acc = (stat_msg_t) { .worker_id = ctx.worker_id };
                    stat_acc_tm = tm_now;
                } else {
                    fprintf(stderr, "worker %u, lcore %u: can't enqueue stat message\n", ctx.worker_id, ctx.lcore_id);
                }
            } else {
                fprintf(stderr, "worker %u, lcore %u: can't get stat message from pool\n", ctx.worker_id, ctx.lcore_id);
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
    if (initialize(&ctx_global, &config, argc, argv) < 0) {
        cleanup(&ctx_global);
        return -1;
    }
    /* Spawn workers */
    unsigned int worker_id = 0;
    unsigned int lcore_id;
    RTE_LCORE_FOREACH_WORKER(lcore_id) {
        ctx_worker_t *worker_ctx = rte_zmalloc(NULL, sizeof(ctx_worker_t), 0);
        if (!worker_ctx) {
            fprintf(stderr, "RTE Memory allocation failed: %s\n", rte_strerror(rte_errno));
            kill(getpid(), SIGTERM);
            break;
        }
        *worker_ctx = (ctx_worker_t) {
            .worker_id = worker_id,
            .lcore_id = lcore_id,
            .port_in_mac = ctx_global.port_in_mac,
            .port_out_mac = ctx_global.port_out_mac,
            .stat_mp = ctx_global.stat_pool,
            .stat_ring = ctx_global.stat_ring,
            .config = config,
        };
        if (rte_eal_remote_launch(worker_main, worker_ctx, lcore_id) < 0) {
            fprintf(stderr, "RTE EAL Remote launch failed:: %s\n", rte_strerror(rte_errno));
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
            .lcore_id = rte_get_main_lcore(),
            .port_in_mac = ctx_global.port_in_mac,
            .port_out_mac = ctx_global.port_out_mac,
            .stat_mp = ctx_global.stat_pool,
            .stat_ring = ctx_global.stat_ring,
            .config = config,
        };
        printf("worker %u at main lcore %u start ... \n", wctx.worker_id, wctx.lcore_id);
    }

    printf("statistic bar legend:\n");
    printf("    RX/TX/DX - Receive/Transmit aka Forward/Drop\n");
    printf("    pi/bi - packets/bytes per interval (%u milliseconds)\n", config.state_ms_report);
    printf("    p/b   - packets/bytes cumulative\n");
    printf("press Ctrl-c to exit\n");

    setlocale(LC_ALL, ""); /* make aggregation stat line beatiful */
    stat_msg_t stat_aggr = {0};
    uint64_t   rx_packets_prev = 0;
    uint64_t   rx_bytes_prev = 0;
    uint64_t   stat_report_tm = rte_get_timer_cycles();
    uint64_t   rate_reset_tm = stat_report_tm;
    uint64_t   timer_hz = rte_get_timer_hz();
    while (!rte_atomic32_read(&shared_flags->quit)) {
        if (config.work_at_main) {
            /* do the worker job; it is safe to accumulate directly to main counters */
            wnp_rx = pkt_burst_process(&wctx, &wctx_int, &stat_aggr);
            /* rate limit control */
            uint64_t tm_now = rte_get_timer_cycles();
            if (config.rate_ms_reset && ((tm_now - rate_reset_tm) * 1000 / timer_hz >= config.rate_ms_reset)) {
                wctx_int.rate_count = 0;
                rate_reset_tm = tm_now;
            }
        }
        /* aggregate statistics from workers on other lcores */
        stat_msg_t *msgs[MSG_BURST_SIZE];
        uint32_t    msgs_avail = 0;
        if (ctx_global.lcores_cnt > 1)
        {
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
        }
        /* interactive statistic bar */
        uint64_t tm_now = rte_get_timer_cycles();
        if ((tm_now - stat_report_tm) * 1000 / timer_hz >= config.state_ms_report) {
            printf("\x1b[2K");
            printf(
                "\r %'lu RX-pi| %'lu RX-bi| %'lu RX-p| %'lu RX-b| %'lu TX-p| %'lu TX-b| %'lu DX-p| %'lu DX-b",
                stat_aggr.rx_packets - rx_packets_prev,
                stat_aggr.rx_bytes - rx_bytes_prev,
                stat_aggr.rx_packets,
                stat_aggr.rx_bytes,
                stat_aggr.tx_packets,
                stat_aggr.tx_bytes,
                stat_aggr.dx_packets,
                stat_aggr.dx_bytes);
            fflush(stdout);
            rx_packets_prev = stat_aggr.rx_packets;
            rx_bytes_prev = stat_aggr.rx_bytes;
            stat_report_tm = rte_get_timer_cycles();
        } else  if ((wnp_rx == 0) && (msgs_avail == 0)) {
            rte_pause();
        }
    }

    /* Waiting for other lcores */
    RTE_LCORE_FOREACH_WORKER(lcore_id) {
        rte_eal_wait_lcore(lcore_id);
    }

    cleanup(&ctx_global);

    return 0;
}
