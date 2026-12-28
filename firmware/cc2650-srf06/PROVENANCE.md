## hello-world-nullradio.cc2650-srf06

- **Source**: contiki-ng commit `0b7f04d380c11bf27e8c48381184cee4e693fa92`
- **Source path**: `examples/hello-world` (file: `hello-world.c`)
- **TARGET**: `cc26x0-cc13x0`
- **BOARD**: `srf06/cc26x0`
- **Make args**: `DEFINES=NETSTACK_CONF_RADIO=nullradio_driver`
- **Toolchain**: host
- **Built**: 2026-11-16T18:30:48Z by Mateusz Banaszek
- **Build command**: `tools/build-device-firmware.sh --target cc26x0-cc13x0 --board srf06/cc26x0 --example examples/hello-world --output firmware/cc2650-srf06/hello-world-nullradio.cc2650-srf06 --make-args "DEFINES=NETSTACK_CONF_RADIO=nullradio_driver" --local`

## shell-nullradio.cc2650-srf06

- **Source**: contiki-ng commit `0b7f04d380c11bf27e8c48381184cee4e693fa92`
- **Source path**: `examples/libs/shell` (file: `example.c`)
- **TARGET**: `cc26x0-cc13x0`
- **BOARD**: `srf06/cc26x0`
- **Make args**: `DEFINES=NETSTACK_CONF_RADIO=nullradio_driver`
- **Toolchain**: host
- **Built**: 2026-11-21T16:12:01Z by Mateusz Banaszek
- **Build command**: `tools/build-device-firmware.sh --target cc26x0-cc13x0 --board srf06/cc26x0 --example examples/libs/shell --output firmware/cc2650-srf06/shell-nullradio.cc2650-srf06 --make-args "DEFINES=NETSTACK_CONF_RADIO=nullradio_driver" --local`

## button-hal-nullradio.cc2650-srf06

- **Source**: contiki-ng commit `0b7f04d380c11bf27e8c48381184cee4e693fa92`
- **Source path**: `examples/dev/button-hal` (file: `button-hal-example.c`)
- **TARGET**: `cc26x0-cc13x0`
- **BOARD**: `srf06/cc26x0`
- **Make args**: `DEFINES=NETSTACK_CONF_RADIO=nullradio_driver`
- **Toolchain**: host
- **Built**: 2026-11-21T19:52:24Z by Mateusz Banaszek
- **Build command**: `tools/build-device-firmware.sh --target cc26x0-cc13x0 --board srf06/cc26x0 --example examples/dev/button-hal --output firmware/cc2650-srf06/button-hal-nullradio.cc2650-srf06 --make-args "DEFINES=NETSTACK_CONF_RADIO=nullradio_driver" --local`

## nullnet-broadcast-ieee.cc2650-srf06

- **Source**: contiki-ng commit `0b7f04d380c11bf27e8c48381184cee4e693fa92`
- **Source path**: `examples/nullnet` (file: `nullnet-broadcast.c`)
- **TARGET**: `cc26x0-cc13x0`
- **BOARD**: `srf06/cc26x0`
- **Toolchain**: host
- **Built**: 2026-12-18T10:17:05Z by Mateusz Banaszek
- **Build command**: `tools/build-device-firmware.sh --target cc26x0-cc13x0 --board srf06/cc26x0 --example examples/nullnet --output firmware/cc2650-srf06/nullnet-broadcast-ieee.cc2650-srf06 --source-file nullnet-broadcast --local`

## nullnet-broadcast-ieee-with-trace.cc2650-srf06

Before building this, apply the `firmware/cc2650-srf06/contiki-ng-trace-rfcore-csma.patch` patch to Contiki-NG.

- **Source**: contiki-ng commit `0b7f04d380c11bf27e8c48381184cee4e693fa92` with the patch!
- **Source path**: `examples/nullnet` (file: `nullnet-broadcast.c`)
- **TARGET**: `cc26x0-cc13x0`
- **BOARD**: `srf06/cc26x0`
- **Toolchain**: host
- **Built**: 2026-12-18T10:21:11Z by Mateusz Banaszek
- **Build command**: `tools/build-device-firmware.sh --target cc26x0-cc13x0 --board srf06/cc26x0 --example examples/nullnet --output firmware/cc2650-srf06/nullnet-broadcast-ieee-with-trace.cc2650-srf06 --source-file nullnet-broadcast --local`

## udp-server-ieee.cc2650-srf06

- **Source**: contiki-ng commit `0b7f04d380c11bf27e8c48381184cee4e693fa92`
- **Source path**: `examples/rpl-udp` (file: `udp-server.c`)
- **TARGET**: `cc26x0-cc13x0`
- **BOARD**: `srf06/cc26x0`
- **Toolchain**: host
- **Built**: 2026-12-18T10:17:16Z by Mateusz Banaszek
- **Build command**: `tools/build-device-firmware.sh --target cc26x0-cc13x0 --board srf06/cc26x0 --example examples/rpl-udp --output firmware/cc2650-srf06/udp-server-ieee.cc2650-srf06 --source-file udp-server --local`

## udp-client-ieee.cc2650-srf06

- **Source**: contiki-ng commit `0b7f04d380c11bf27e8c48381184cee4e693fa92`
- **Source path**: `examples/rpl-udp` (file: `udp-client.c`)
- **TARGET**: `cc26x0-cc13x0`
- **BOARD**: `srf06/cc26x0`
- **Toolchain**: host
- **Built**: 2026-12-18T10:17:25Z by Mateusz Banaszek
- **Build command**: `tools/build-device-firmware.sh --target cc26x0-cc13x0 --board srf06/cc26x0 --example examples/rpl-udp --output firmware/cc2650-srf06/udp-client-ieee.cc2650-srf06 --source-file udp-client --local`
