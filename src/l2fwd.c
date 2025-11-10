#include <rte_eal.h>
#include <rte_ether.h>
#include <rte_ethdev.h>
#include <rte_mbuf.h>
#include <rte_lcore.h>
#include <signal.h>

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
        printf("worker %u: read %u packets\n", lcore_id, nb_rx);

        if (nb_rx > 0) {
            const uint16_t nb_tx = rte_eth_tx_burst(tx_port, 0, bufs, nb_rx);
            for (uint16_t i = nb_tx; i < nb_rx; i++) {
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
    if (rte_eth_dev_count_avail() != 2) {
        rte_exit(EXIT_FAILURE, "Need 2 ports exactly\n");
    }

    struct rte_mempool *mbuf_pool = rte_pktmbuf_pool_create(
        "mbuf_pool", 8191, 0, 0, RTE_MBUF_DEFAULT_BUF_SIZE, rte_socket_id());

    for (int port = 0; port < 2; port++) {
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
    for (int port = 0; port < 2; port++) {
        rte_eth_dev_stop(port);
    }
    rte_mempool_free(mbuf_pool);
    rte_eal_cleanup();

    return 0;
}
