### First Run

After successful compilation, it's time to run the program. Try the following:
```bash
$ sudo ./l2fwd -- --help
Usage: 
    l2fwd [EAL options] -- [Application options]
Show detailed list of EAL options:
    l2fwd --help
Application options:
    --help (-h)                : Show this help message
    --work-at-main (-w)        : Do worker job on main lcore (default: off)
    --rate-sz-drop (-d) <int>  : Rate Limit DROP Mark, in packets count (allowed range: 0..10000, default: 0)
    --rate-sz-reset (-r) <int> : Rate Limit RESET Mark, in packets count (allowed range: 0..10000, default: 0)
    --rate-ms-reset (-R) <int> : Rate Limit RESET Mark, in milliseconds (allowed range: 0..60000, default: 0)
    --stat-ms-aggr (-s) <int>  : Statistics Aggregation interval, in milliseconds (allowed range: 1..1000, default: 10)
    --stat-ms-repo (-S) <int>  : Statistics Report interval, in milliseconds (allowed range: 1..60000, default: 1000)
    --ipv4-filter (-i) <str>   : Filtering list of ipv4 addresses, space-separated; up to 128 items, default: none
    --ipv6-filter (-I) <str>   : Filtering list of ipv6 addresses, space-separated; up to 128 items, default: none
```

You should see output like this, with a description of the application options and expected values, if applicable. All EAL options are also available and specified before the `--` separator.


## Load Testing

Prepare the Forwarder for the load tests. Firstly, decide on the lcores to be used for testing. Let's assume we have a single-socket 6-core hyperthreaded machine with next topology
```bash
$ lscpu -e
CPU NODE SOCKET CORE L1d:L1i:L2:L3 ONLINE    MAXMHZ   MINMHZ      MHZ
  0    0      0    0 0:0:0:0          yes 4100.0000 800.0000 899.9850
  1    0      0    1 1:1:1:0          yes 4100.0000 800.0000 899.8470
  2    0      0    2 2:2:2:0          yes 4100.0000 800.0000 899.9900
  3    0      0    3 3:3:3:0          yes 4100.0000 800.0000 900.0310
  4    0      0    4 4:4:4:0          yes 4100.0000 800.0000 899.9830
  5    0      0    5 5:5:5:0          yes 4100.0000 800.0000 900.0540
  6    0      0    0 0:0:0:0          yes 4100.0000 800.0000 899.9540
  7    0      0    1 1:1:1:0          yes 4100.0000 800.0000 901.5070
  8    0      0    2 2:2:2:0          yes 4100.0000 800.0000 900.0270
  9    0      0    3 3:3:3:0          yes 4100.0000 800.0000 900.8300
 10    0      0    4 4:4:4:0          yes 4100.0000 800.0000 900.0000
 11    0      0    5 5:5:5:0          yes 4100.0000 800.0000 901.0370

```
Then reserve 0-4 lcores for the forwarder workers, and lcore 5 for traffic generator worker, avoid using 6-12 lcores on the same physical cores. By default, the forwarder spawns workers on all available lcores except main, and uses main lcore for management tasks only, let's load it with a worker task also, specifying `--work-at-main` option.

As for ports, the program expects exactly two ports to be specified, in order `input`, `output`. Virtualize them using TAP PMD. 

So, run the forwarder with the next command:
```bash
sudo ./l2fwd -l 0,1,2,3,4 --vdev=net_tap0,iface=fwdin --vdev=net_tap1,iface=fwdout --file-prefix=fwd -- --work-at-main
EAL: Detected CPU lcores: 12
EAL: Detected NUMA nodes: 1
EAL: Detected shared linkage of DPDK
EAL: Multi-process socket /var/run/dpdk/fwd/mp_socket
EAL: Selected IOVA mode 'PA'
EAL initialization complete
SIGINT / SIGTERM / SIGHUP signals are awaiting to quit
worker 0 at lcore 1 start ... 
worker 1 at lcore 2 start ... 
worker 2 at lcore 3 start ... 
worker 3 at lcore 4 start ... 
worker 4 at main lcore 0 start ... 
Aggregation statistic every 1000 ms interval
   past interval RX:                0 packets (   0.00  P),                    0 bytes (   0.00  B)
   past interval TX:                0 packets (   0.00  P),                    0 bytes (   0.00  B)
           total RX:               17 packets (  17.00  P),                 1888 bytes (   1.84 KB)
           total TX:               17 packets (  17.00  P),                 1888 bytes (   1.84 KB)
           total DX:                0 packets (   0.00  P),                    0 bytes (   0.00  B)
   press Ctrl-c to quit
```
Right after initialization both `fwdin` and `fwdout` interfaces should be created and become system visible. One second after, statistics will be displayed indicating the receiving and transmitting bandwidth and the receiving, transmitting and dropping cumulative values.
> We have a dozen packets on RX/TX counters just a few seconds after start because the operational system explores new-created TAP interfaces. Most of these packets are IPV6 ICMP.

Now use `dpdk-testpmd` tool as a traffic generator. Take lcore 5 for workers' needs, and 11 lcore (on the same pcore) for management.
```bash
$ sudo sudo dpdk-testpmd -l 5,11 --main-lcore=11 --vdev=net_tap0,remote=fwdin --file-prefix=generator -- --txq=1 --rxq=1 --nb-cores=1 --forward-mode=flowgen --auto-start -i
....
Logical Core 5 (socket 0) forwards packets on 1 streams:
  RX P=0/Q=0 (socket 0) -> TX P=0/Q=0 (socket 0) peer=02:00:00:00:00:00
....
testpmd> quit
Telling cores to stop...
Waiting for lcores to finish...

  ---------------------- Forward statistics for port 0  ----------------------
  RX-packets: 18             RX-dropped: 0             RX-total: 18
  TX-packets: 11676576       TX-dropped: 0             TX-total: 11676576
  ----------------------------------------------------------------------------

  +++++++++++++++ Accumulated forward statistics for all ports+++++++++++++++
  RX-packets: 18             RX-dropped: 0             RX-total: 18
  TX-packets: 11676576       TX-dropped: 0             TX-total: 11676576
  ++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++++

```
As we see on the block above, the generator is working with 1 lcore/queues.

```bash
Aggregation statistic every 1000 ms interval
   past interval RX:                0 packets (   0.00  P),                    0 bytes (   0.00  B)
   past interval TX:                0 packets (   0.00  P),                    0 bytes (   0.00  B)
           total RX:         11661839 packets (  11.66 MP),            699711608 bytes ( 667.29 MB)
           total TX:         11661831 packets (  11.66 MP),            699710718 bytes ( 667.29 MB)
           total DX:                8 packets (   8.00  P),                  890 bytes ( 890.00  B)
   press Ctrl-c to quit
```
The forwarder statistic is also in place

> We see some unexpected DX packets here, all of them are mailformed (`Eth Type: Unknown (0x0000)`) frames from generator.

We can play with the number of forwarder and generator cores. For example
```bash
# 3 lcores for forwarder
$ sudo ./l2fwd -l 0,1,2 --vdev=net_tap0,iface=fwdin --vdev=net_tap1,iface=fwdout --file-prefix=fwd -- --work-at-main
...
# 3 workers lcores + 1 management lcore for generator
# Here you can see how far behind the forward counters are from the generator counters. 
# This shows the efficiency of packet generation via dpdk-testpmd
$ sudo dpdk-testpmd -l 3,4,5,11 --main-lcore=11 --vdev=net_tap0,remote=fwdin --file-prefix=generator -- --txq=3 --rxq=3 --nb-cores=4 --forward-mode=flowgen --auto-start
```

## Rate Limiting

The forwarder offers three options for throughput control
* **--rate-sz-drop** - when greater than zero, we use a per-worker packet counter, indexing packets from 1. When the packet counter is greater than or equal to rate-sz-drop, the packet is drop. 
* **--rate-sz-reset** - when greater than zero, and equal to packet counter, packet counter is reset to zero.
* **--rate-ms-reset** - when greater than zero, the packet counter is reset to zero each time an interval is expires.

Let's play with them. 

### Full speed throughput

Run the forwarder and testpmd as in the case above 
```bash
# 5 workers for forwarder, no rate limiting
$ sudo ./l2fwd -l 0,1,2,3,4 --vdev=net_tap0,iface=fwdin --vdev=net_tap1,iface=fwdout --file-prefix=fwd -- --work-at-main

# 1 worker for generator
$ sudo sudo dpdk-testpmd -l 5,11 --main-lcore=11 --vdev=net_tap0,remote=fwdin --file-prefix=generator -- --txq=1 --rxq=1 --nb-cores=1 --forward-mode=flowgen --auto-start

# check throughput after several seconds
Aggregation statistic every 1000 ms interval
   past interval RX:           261261 packets ( 261.26 KP),             15675660 bytes (  14.94 MB)
   past interval TX:           261261 packets ( 261.26 KP),             15675660 bytes (  14.94 MB)
           total RX:          1374617 packets (   1.37 MP),             82478268 bytes (  78.65 MB)
           total TX:          1374609 packets (   1.37 MP),             82477378 bytes (  78.65 MB)
           total DX:                8 packets (   8.00  P),                  890 bytes ( 890.00  B)

```

### Limit throughput to 50% of full speed

**--rate-sz-reset** allows setting relative throughput, with some percentage of full speed.

One of possible examples is to set `--rate-sz-drop 6 --rate-sz-reset 10`. That means: process 1..5 packets, drop 6..10 packets, reset packets counter to 0. A new one packet takes index 1

```bash
# 5 workers for forwarder, pass 5 packets for each 10
$ sudo ./l2fwd -l 0,1,2,3,4 --vdev=net_tap0,iface=fwdin --vdev=net_tap1,iface=fwdout --file-prefix=fwd -- --work-at-main --rate-sz-drop 6 --rate-sz-reset 10

# 1 worker for generator
$ sudo sudo dpdk-testpmd -l 5,11 --main-lcore=11 --vdev=net_tap0,remote=fwdin --file-prefix=generator -- --txq=1 --rxq=1 --nb-cores=1 --forward-mode=flowgen --auto-start

# check throughput after several seconds
Aggregation statistic every 1000 ms interval
   past interval RX:           263463 packets ( 263.46 KP),             15807780 bytes (  15.07 MB)
   past interval TX:           131734 packets ( 131.73 KP),              7904040 bytes (   7.53 MB)
           total RX:          4188676 packets (   4.18 MP),            251321848 bytes ( 239.67 MB)
           total TX:          2094343 packets (   2.09 MP),            125661114 bytes ( 119.83 MB)
           total DX:          2094333 packets (   2.09 MP),            125660734 bytes ( 119.83 MB)
   press Ctrl-c to quit
```

### The other options are to set a relative throughput limit

| --rate-sz-drop value | --rate-sz-reset value | effect                                       |
|----------------------|-----------------------|----------------------------------------------|
| 1                    | any value             | drop all packets (  0% throughput)           |
| 11                   | 10                    | pass all packets (100% throughput)           |
| 2                    | 10                    | 10% throughput                               |
| 10                   | 10                    | 90% throughput                               |
| 201                  | 0                     | pass 200 packets per worker, drop all others |

> throughput accurracy would be better for bigger intervals, like `--rate-sz-drop 101 --rate-sz-reset 1000`


### Time-based throughput

**--rate-ms-reset** option allows setting absolute throughput independ of full speed.

For example, set a limit to 10000 packets per second per worker
```bash
# 5 workers for forwarder, pass 100 packets for each 100 milliseconds
$ sudo ./l2fwd -l 0,1,2,3,4 --vdev=net_tap0,iface=fwdin --vdev=net_tap1,iface=fwdout --file-prefix=fwd -- --work-at-main --rate-sz-drop 101 --rate-ms-reset 100

# 1 worker for generator
$ sudo sudo dpdk-testpmd -l 5,11 --main-lcore=11 --vdev=net_tap0,remote=fwdin --file-prefix=generator -- --txq=1 --rxq=1 --nb-cores=1 --forward-mode=flowgen --auto-start

# check throughput after several seconds
# throughtput values aggregated from all workers as well as cummulative values
Aggregation statistic every 1000 ms interval
   past interval RX:           298359 packets ( 298.35 KP),             17901540 bytes (  17.07 MB)
   past interval TX:             5014 packets (   5.01 KP),               300840 bytes ( 293.78 KB)
           total RX:          3446455 packets (   3.44 MP),            206788588 bytes ( 197.20 MB)
           total TX:            56166 packets (  56.16 KP),              3370818 bytes (   3.21 MB)
           total DX:          3390289 packets (   3.39 MP),            203417770 bytes ( 193.99 MB)
   press Ctrl-c to quit

```