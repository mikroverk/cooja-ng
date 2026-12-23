# TI CC2650 on SmartRF06EB — emulator vs. silicon

## test-nullnet-ieee trace (single node)

Each line is prefixed with a timestamp in milliseconds relative to the first log line.
The lines are timestamped by the testbed's UART capture service, so they aren't accurate
enough to tune the model, but should be accurate enough to verify the simulation look
realistic.

```
0      ieee-mode: init
2      ieee-mode: on
2      rf-core: rf_core_boot
3      rf-core: rf_core_power_up
4      rf-core: rf_core_send_cmd
6      rf-core: rf_core_start_rat
7      rf-core: rf_core_send_cmd
8      rf-core: rf_core_send_cmd
9      rf-core: rf_core_send_cmd
10     ieee-mode: get_value
11     ieee-mode: on
12     on: We were on. PD=1, RX=0x0002 
16     [INFO: Main      ] Starting Contiki-NG-release/v5.2-19-g2d736029c-dirty
17     [INFO: Main      ] - Routing: nullrouting
21     [INFO: Main      ] - Net: nullnet
22     [INFO: Main      ] - MAC: CSMA
22     [INFO: Main      ] - 802.15.4 PANID: 0xabcd
25     [INFO: Main      ] - 802.15.4 Default channel: 26
27     [INFO: Main      ] Node ID: 1
29     [INFO: Main      ] Link-layer address: 0012.4b00.0001.0001
30     ieee-mode: set_value
33     rf-core: rf_core_send_cmd
33     rf-core: rf_core_send_cmd
34     rf-core: rf_core_restart_rat
36     rf-core: rf_core_stop_rat
37     rf-core: rf_core_send_cmd
38     rf-core: rf_core_start_rat
39     rf-core: rf_core_send_cmd
41     rf-core: rf_core_check_rat_overflow
42     rf-core: rf_core_send_cmd
43     ieee-mode: set_value
44     rf-core: rf_core_send_cmd
45     rf-core: rf_core_send_cmd
47     rf-core: rf_core_restart_rat
48     rf-core: rf_core_stop_rat
49     rf-core: rf_core_send_cmd
50     rf-core: rf_core_start_rat
52     rf-core: rf_core_send_cmd
54     rf-core: rf_core_check_rat_overflow
54     rf-core: rf_core_send_cmd
56     ieee-mode: set_value
58     rf-core: rf_core_send_cmd
58     rf-core: rf_core_send_cmd
59     rf-core: rf_core_send_cmd
60     ieee-mode: get_value
64     [INFO: CC26x0/CC13x0] TI SmartRF06EB + CC26xx EM
66     [INFO: CC26x0/CC13x0]  RF: Channel 26ieee-mode: get_value
67     , PANID 0xABCD
8005   [INFO: App       ] Sending 0 to (NULL LL addr)
8010   [INFO: CSMA      ] sending to 0000.0000.0000.0000, len 4, seqno 116, queue length 1, free packets 7
8013   [DBG : CSMA      ] scheduling transmission in 3 ticks, NB=0, BE=3
8030   [INFO: CSMA      ] preparing packet for 0000.0000.0000.0000, seqno 116, tx 0, queue 1
8032   ieee-mode: receiving_packet
8033   rf-core: rf_core_send_cmd
8034   rf-core: rf_core_send_cmd
8035   ieee-mode: transmit
8038   rf-core: rf_core_send_cmd
8038   rf-core: rf_core_send_cmd
8041   [INFO: CSMA      ] tx to 0000.0000.0000.0000, seqno 116, status 0, tx 0, coll 0
8045   [INFO: CSMA      ] packet sent to 0000.0000.0000.0000, seqno 116, status 0, tx 1, coll 0
8049   [DBG : CSMA      ] free_queued_packet, queue length 0, free packets 8
13483  ieee-mode: read_frame
13485  rf-core: rf_core_check_rat_overflow
13488  [INFO: CSMA      ] received packet from 0012.4b00.0002.0002, seqno 174, len 4
13492  [INFO: App       ] Received 0 from 0012.4b00.0002.0002
13492  ieee-mode: read_frame
16000  [INFO: App       ] Sending 1 to (NULL LL addr)
16005  [INFO: CSMA      ] sending to 0000.0000.0000.0000, len 4, seqno 117, queue length 1, free packets 7
16009  [DBG : CSMA      ] scheduling transmission in 0 ticks, NB=0, BE=3
16012  [INFO: CSMA      ] preparing packet for 0000.0000.0000.0000, seqno 117, tx 0, queue 1
16014  ieee-mode: receiving_packet
16015  rf-core: rf_core_send_cmd
16016  rf-core: rf_core_send_cmd
16017  ieee-mode: transmit
16018  rf-core: rf_core_send_cmd
16019  rf-core: rf_core_send_cmd
16023  [INFO: CSMA      ] tx to 0000.0000.0000.0000, seqno 117, status 0, tx 0, coll 0
16028  [INFO: CSMA      ] packet sent to 0000.0000.0000.0000, seqno 117, status 0, tx 1, coll 0
16031  [DBG : CSMA      ] free_queued_packet, queue length 0, free packets 8
21528  ieee-mode: read_frame
21531  rf-core: rf_core_check_rat_overflow
21534  [INFO: CSMA      ] received packet from 0012.4b00.0002.0002, seqno 175, len 4
21536  [INFO: App       ] Received 1 from 0012.4b00.0002.0002
21537  ieee-mode: read_frame
23999  [INFO: App       ] Sending 2 to (NULL LL addr)
24004  [INFO: CSMA      ] sending to 0000.0000.0000.0000, len 4, seqno 118, queue length 1, free packets 7
24007  [DBG : CSMA      ] scheduling transmission in 3 ticks, NB=0, BE=3
24024  [INFO: CSMA      ] preparing packet for 0000.0000.0000.0000, seqno 118, tx 0, queue 1
24026  ieee-mode: receiving_packet
24027  rf-core: rf_core_send_cmd
24028  rf-core: rf_core_send_cmd
24029  ieee-mode: transmit
24032  rf-core: rf_core_send_cmd
24032  rf-core: rf_core_send_cmd
24035  [INFO: CSMA      ] tx to 0000.0000.0000.0000, seqno 118, status 0, tx 0, coll 0
24040  [INFO: CSMA      ] packet sent to 0000.0000.0000.0000, seqno 118, status 0, tx 1, coll 0
24043  [DBG : CSMA      ] free_queued_packet, queue length 0, free packets 8
29522  ieee-mode: read_frame
29524  rf-core: rf_core_check_rat_overflow
29528  [INFO: CSMA      ] received packet from 0012.4b00.0002.0002, seqno 176, len 4
29531  [INFO: App       ] Received 2 from 0012.4b00.0002.0002
```
