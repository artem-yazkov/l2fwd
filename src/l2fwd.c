#include <stdbool.h>
#include <netinet/in.h>

#include <rte_atomic.h>
#include <rte_eal.h>
#include <rte_ether.h>
#include <rte_ethdev.h>
#include <rte_malloc.h>
#include <rte_mbuf.h>
#include <rte_mempool.h>
#include <rte_lcore.h>
#include <signal.h>

typedef struct config_s {
    bool             work_at_main;
    uint16_t         filt_ipv4_cnt;
    uint16_t         filt_ipv6_cnt;
    uint32_t        *filt_ipv4;
    struct in6_addr *filt_ipv6;
    uint16_t         rate_linesize;
    uint16_t         rate_watermark;
    uint16_t         rate_ms_reset;
    uint16_t         state_ms_aggr;
    uint16_t         state_ms_report;
} config_t;

typedef struct stats_msg_s {
    uint64_t rx_packets;
    uint64_t tx_packets;
    uint64_t rx_bytes;
    uint64_t tx_bytes;
    uint64_t drop_packets;
    uint16_t worker_id;
} stats_msg_t;

typedef struct shared_flags_s {
    rte_atomic16_t  quit;
    uint8_t         paddings[RTE_CACHE_LINE_SIZE - sizeof(rte_atomic16_t)];
} __rte_cache_aligned shared_flags_t;

typedef struct ctx_worker_s {
    uint16_t                worker_id;
    uint16_t                socket_id;
    uint16_t                core_id;
    struct rte_mempool     *stat_mp;
    struct rte_ring        *stat_ring;
    struct shared_flags_t  *shared_flags;
    config_t                config;
} ctx_worker_t;

typedef struct ctx_global_s {
    uint16_t             sock_cnt;
    uint16_t            *sock_idxs;
    uint16_t            *core_cnts;

    struct rte_mempool **pack_pools;
    struct rte_mempool **stat_pools;
    struct rte_ring    **stat_rings;
    uint16_t             workers_cnt;
    uint16_t            *workers;
    shared_flags_t      *shared_flags;
} ctx_global_t;

#define BURST_SIZE 64
#define PORT_IN     0
#define PORT_OUT    1
#define PORTS_CNT   2

int initialize_aargs(config_t *config, int argc, char **argv)
{
    *config = (config_t) {
        .rate_ms_reset = 10,
        .state_ms_aggr = 10,
        .state_ms_report = 1000
    };
    (void) argc; (void) argv;

    return 0;
}

int initialize_port(uint16_t port_id, uint16_t rxq_cnt, uint16_t txq_cnt, struct rte_mempool *pkt_pool)
{
    struct rte_eth_dev_info dev_info;
    if (rte_eth_dev_info_get(port_id, &dev_info) < 0) {
        return -1;
    }
    struct rte_eth_conf port_conf = {
        .rxmode = {
            .mq_mode        = RTE_ETH_MQ_RX_NONE,
            .mtu            = RTE_ETHER_MAX_LEN,
            .offloads       =
                RTE_ETH_RX_OFFLOAD_CHECKSUM |
                RTE_ETH_RX_OFFLOAD_IPV4_CKSUM |
                RTE_ETH_RX_OFFLOAD_UDP_CKSUM  |
                RTE_ETH_RX_OFFLOAD_TCP_CKSUM,
        },
        .txmode = {
            .mq_mode        = RTE_ETH_MQ_TX_NONE,
            .offloads       =
                RTE_ETH_TX_OFFLOAD_IPV4_CKSUM |
                RTE_ETH_TX_OFFLOAD_UDP_CKSUM  |
                RTE_ETH_TX_OFFLOAD_TCP_CKSUM,
        },
        .intr_conf = {
            .lsc = 0,
        },
    };
    port_conf.rxmode.offloads &= dev_info.rx_offload_capa;
    port_conf.txmode.offloads &= dev_info.tx_offload_capa;

    return rte_eth_dev_configure(port_id, rxq_cnt, txq_cnt, &port_conf);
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

    /* Find workers count */
    if ((rte_lcore_count() < 2 ) && !config->work_at_main) {
        fprintf(stderr, "At least one worker is expected. "
                        "Either increase the number of lcores or run with --work-at-main option\n");
        return -1;
    }
    ctx->workers_cnt = config->work_at_main ? rte_lcore_count() : rte_lcore_count() - 1;

    /* Configure ports */
    // TODO: detect and care about cross socket mode


    /* Group lcores by sockets */
    uint16_t socket_groups[RTE_MAX_NUMA_NODES] = {0};
    uint16_t lcore_id;
    RTE_LCORE_FOREACH(lcore_id) {
        const uint16_t socket_id = rte_lcore_to_socket_id(lcore_id);
        if (socket_id < RTE_MAX_NUMA_NODES) {
            if (!socket_groups[socket_id]) {
                ctx->sock_cnt++;
            }
            socket_groups[socket_id]++;
        }
    }
    ctx->sock_idxs = rte_zmalloc(NULL, sizeof(uint16_t) * ctx->sock_cnt, 0);
    ctx->core_cnts = rte_zmalloc(NULL, sizeof(uint16_t) * ctx->sock_cnt, 0);
    if (!ctx->pack_pools || !ctx->core_cnts) {
        fprintf(stderr, "RTE memory allocation failed: %s\n", rte_strerror(rte_errno));
        return -1;
    }
    for (uint16_t isock = 0, igroup = 0; igroup < RTE_MAX_NUMA_NODES; igroup++) {
        if (socket_groups[igroup] && (isock < ctx->sock_cnt)) {
            ctx->sock_idxs[isock] = igroup;
            ctx->core_cnts[isock] = socket_groups[igroup];
            isock++;
        }
    }

    /* Create per-socket buffers and rings */
    ctx->pack_pools = rte_zmalloc(NULL, sizeof(struct rte_mempool *) * ctx->sock_cnt, 0);
    if (!ctx->pack_pools) {
        fprintf(stderr, "RTE memory allocation failed: %s\n", rte_strerror(rte_errno));
        return -1;
    }
    for (int isock = 0; isock < ctx->sock_cnt; isock++) {
        char rte_name[32];

        /* packets pool */
        snprintf(rte_name, sizeof(rte_name), "pack_pool_socket_%d", isock);
        ctx->pack_pools[isock] = rte_pktmbuf_pool_create(
            rte_name,
            8192 * ctx->core_cnts[isock],
            256, 0, RTE_MBUF_DEFAULT_BUF_SIZE, isock);
        if (!ctx->pack_pools[isock]) {
            fprintf(stderr, "RTE memory allocation failed: %s\n", rte_strerror(rte_errno));
            return -1;
        }

        /* stat messages pool */
        snprintf(rte_name, sizeof(rte_name), "stat_pool_socket_%d", isock);
        ctx->stat_pools[isock] = rte_mempool_create(
            rte_name,           /* name */
            1024,               /* num elements */
            sizeof(stats_msg_t),/* element size */
            256,                /* per-lcore cache */
            0,                  /* private data size */
            NULL, NULL,         /* obj_init, obj_init_arg */
            NULL, NULL,         /* obj_init (per-lcore), arg */
            isock,              /* socket id */
            0                   /* flags */
        );
        if (!ctx->stat_pools[isock]) {
            fprintf(stderr, "RTE memory allocation failed: %s\n", rte_strerror(rte_errno));
            return -1;
        }

        /* stat messages ring */
        snprintf(rte_name, sizeof(rte_name), "stat_ring_socket_%d", isock);
        ctx->stat_rings[isock] = rte_ring_create(
            rte_name,
            1024,
            isock,
            RING_F_SC_DEQ
        );
        if (!ctx->stat_rings[isock]) {
            fprintf(stderr, "RTE memory allocation failed: %s\n", rte_strerror(rte_errno));
            return -1;
        }
    }

    return 0;
}

void cleanup(const ctx_global_t *ctx)
{
    for (int isock = 0; isock < ctx->sock_cnt; isock++) {
        rte_ring_free(ctx->stat_rings[isock]);
        rte_mempool_free(ctx->stat_pools[isock]);
        rte_mempool_free(ctx->pack_pools[isock]);
    }
    rte_free(ctx->pack_pools);
    rte_free(ctx->stat_pools);
    rte_free(ctx->stat_rings);

    printf("Cleaning up EAL...\n");
    rte_eal_cleanup();

    printf("EAL cleanup complete\n");

    rte_free(ctx->sock_idxs);
    rte_free(ctx->core_cnts);
    rte_free(ctx->shared_flags);
    rte_free(ctx->workers);
}


int main(const int argc, char *argv[])
{
    config_t config = {0};
    ctx_global_t ctx_global = {0};

    initialize(&ctx_global, &config, argc, argv);

    cleanup(&ctx_global);

    return 0;
}

#if 0
#define BURST_SIZE 64
static volatile bool force_quit = false;

static void signal_handler(const int signum) {
    (void)signum;
    force_quit = true;
}

static int worker_main(void *arg)
{
    (void)arg;

    const uint16_t rx_port = 0;
    const uint16_t tx_port = 1;
    const unsigned int lcore_id = rte_lcore_id();

    printf("Worker %u: %u -> %u\n", lcore_id, rx_port, tx_port);

    while (!force_quit) {
        struct rte_mbuf *bufs[BURST_SIZE];
        const uint16_t nb_rx = rte_eth_rx_burst(rx_port, 0, bufs, BURST_SIZE);
        if (1) {
            printf("worker %u: read %u packets\n", lcore_id, nb_rx);
            for (uint16_t i = 0; i < nb_rx; i++) {
                rte_pktmbuf_free(bufs[i]);
            }
        }
    }

    return 0;
}

int main(const int argc, char *argv[])
{
    /* EAL and Ports initialization */
    if (rte_eal_init(argc, argv) < 0) {
        rte_exit(EXIT_FAILURE, "EAL init failed\n");
    }
    if (rte_lcore_count() < 2)
    {
        rte_exit(EXIT_FAILURE, "Need 2 lcores at least\n");
    }
    //if (rte_eth_dev_count_avail() != 2) {
    //    rte_exit(EXIT_FAILURE, "Need 2 ports exactly\n");
    //}

    struct rte_mempool *mbuf_pool = rte_pktmbuf_pool_create(
        "mbuf_pool", 8191, 0, 0, RTE_MBUF_DEFAULT_BUF_SIZE, rte_socket_id());

    for (int port = 0; port < 1; port++) {
        struct rte_eth_conf port_conf = {0};
        port_conf.rxmode.mtu = RTE_ETHER_MAX_LEN;
        port_conf.txmode.mq_mode = RTE_ETH_MQ_TX_NONE;
        rte_eth_dev_configure(port, 1, 1, &port_conf);

        rte_eth_rx_queue_setup(port, 0, 128, rte_eth_dev_socket_id(port), NULL, mbuf_pool);
        rte_eth_tx_queue_setup(port, 0, 256, rte_eth_dev_socket_id(port), NULL);
        rte_eth_dev_start(port);
        rte_eth_promiscuous_enable(port);
    }

    printf("Starting... Press Ctrl+C to stop\n");

    signal(SIGINT, signal_handler);

    /* Spawn workers on all lcores */
    unsigned int worker_count = 0;
    unsigned int lcore_id;

    RTE_LCORE_FOREACH_WORKER(lcore_id) {
        rte_eal_remote_launch(worker_main, NULL, lcore_id);
        worker_count++;
    }

    /* Wait workers termination */
    if (worker_count > 0) {
        printf("Launched %u workers\n", worker_count);
        RTE_LCORE_FOREACH_WORKER(lcore_id) {
            rte_eal_wait_lcore(lcore_id);
        }
    } else {
        printf("No workers created, exit immidiately\n");
    }

    /* Stop Ports, cleanup EAL */
    for (int port = 0; port < 1; port++) {
        rte_eth_dev_stop(port);
        rte_eth_dev_close(port);
    }
    rte_mempool_free(mbuf_pool);
    rte_eal_cleanup();

    return 0;
}
#endif