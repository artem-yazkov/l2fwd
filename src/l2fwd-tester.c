#include <rte_eal.h>
#include <rte_ether.h>
#include <rte_ethdev.h>
#include <rte_mbuf.h>
#include <rte_lcore.h>
#include <rte_memcpy.h>
#include <signal.h>


#define BURST_SIZE 64
static volatile bool force_quit = false;

static void signal_handler(const int signum) {
    (void)signum;
    force_quit = true;
}

struct gen_udp_pkt_conf {
    uint16_t port_id;
    uint16_t payload_size;
    uint32_t src_ip;
    uint32_t dst_ip;
    uint16_t src_port;
    uint16_t dst_port;
    struct rte_ether_addr src_mac;
    struct rte_ether_addr dst_mac;
};

static struct rte_mbuf* gen_udp_pkt(struct rte_mempool *mbuf_pool,
                                    const struct gen_udp_pkt_conf *conf) {
    struct rte_mbuf *pkt_mbuf = rte_pktmbuf_alloc(mbuf_pool);
    if (pkt_mbuf == NULL) {
        return NULL;
    }

    /* Calculate packet sizes */
    uint16_t eth_hdr_len = sizeof(struct rte_ether_hdr);
    uint16_t ip_hdr_len = sizeof(struct rte_ipv4_hdr);
    uint16_t udp_hdr_len = sizeof(struct rte_udp_hdr);
    uint16_t total_len = eth_hdr_len + ip_hdr_len + udp_hdr_len + conf->payload_size;

    /* Reserve space in mbuf */
    char *pkt_data = rte_pktmbuf_append(pkt_mbuf, total_len);
    if (pkt_data == NULL) {
        rte_pktmbuf_free(pkt_mbuf);
        return NULL;
    }

    /* Build Ethernet header */
    struct rte_ether_hdr *eth_hdr = (struct rte_ether_hdr *)pkt_data;
    rte_ether_addr_copy(&conf->dst_mac, &eth_hdr->dst_addr);
    rte_ether_addr_copy(&conf->src_mac, &eth_hdr->src_addr);
    eth_hdr->ether_type = rte_cpu_to_be_16(RTE_ETHER_TYPE_IPV4);

    /* Build IP header */
    struct rte_ipv4_hdr *ip_hdr = (struct rte_ipv4_hdr *)(pkt_data + eth_hdr_len);
    ip_hdr->version_ihl = 0x45;
    ip_hdr->type_of_service = 0;
    ip_hdr->total_length = rte_cpu_to_be_16(ip_hdr_len + udp_hdr_len + conf->payload_size);
    ip_hdr->packet_id = 0;
    ip_hdr->fragment_offset = 0;
    ip_hdr->time_to_live = 64;
    ip_hdr->next_proto_id = IPPROTO_UDP;
    ip_hdr->src_addr = rte_cpu_to_be_32(conf->src_ip);
    ip_hdr->dst_addr = rte_cpu_to_be_32(conf->dst_ip);
    ip_hdr->hdr_checksum = 0;
    ip_hdr->hdr_checksum = rte_ipv4_cksum(ip_hdr);

    /* Build UDP header */
    struct rte_udp_hdr *udp_hdr = (struct rte_udp_hdr *)(pkt_data + eth_hdr_len + ip_hdr_len);
    udp_hdr->src_port = rte_cpu_to_be_16(conf->src_port);
    udp_hdr->dst_port = rte_cpu_to_be_16(conf->dst_port);
    udp_hdr->dgram_len = rte_cpu_to_be_16(udp_hdr_len + conf->payload_size);
    udp_hdr->dgram_cksum = 0;

    /* Initialize payload with zeroes */
    char *payload = pkt_data + eth_hdr_len + ip_hdr_len + udp_hdr_len;
    memset(payload, 0, conf->payload_size);

    return pkt_mbuf;
}

static int worker_main(void *arg)
{
    (void)arg;

    uint16_t refcount = 0;
    const uint16_t rx_port = 0;
    const uint16_t tx_port = 1;
    const unsigned int lcore_id = rte_lcore_id();

    printf("Worker %u: flood packets to port %u\n", lcore_id, tx_port);

    while (!force_quit) {
        struct rte_mbuf *pkt_set[BURST_SIZE];
        if (refcount == 0) {
            refcount = 0xff;
            printf("Worker %u: bucket is emply. Generate new burstline. Burst it %u times\n", lcore_id, refcount);

            struct gen_udp_pkt_conf gen_conf = {
                .port_id = lcore_id - 1,
                .payload_size = 102,  // Configurable payload size
                .src_ip = RTE_IPV4(192, 168, 1, 1),
                .dst_ip = RTE_IPV4(192, 168, 1, 2),
                .src_port = 1234,
                .dst_port = 5678,
                .src_mac = {.addr_bytes = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01}},
                .dst_mac = {.addr_bytes = {0x02, 0x00, 0x00, 0x00, 0x00, 0x02}},
            };
            struct rte_mempool *mbuf_pool = rte_mempool_lookup("mbuf_pool");
            pkt_set[0] = gen_udp_pkt(mbuf_pool, &gen_conf);
            for (int ipkt = 1; ipkt < BURST_SIZE; ipkt++) {
                pkt_set[ipkt] = rte_pktmbuf_clone(pkt_set[0], mbuf_pool);
                rte_mbuf_refcnt_set(pkt_set[ipkt], refcount);
            }
        }

        rte_eth_tx_burst(tx_port, 0, pkt_set, BURST_SIZE);
        refcount--;
        if (refcount == 0) {
            // TODO: delete rest of burstline, if remain
            // TODO: check generation limit on TAP interface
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
