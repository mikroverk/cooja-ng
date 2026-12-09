# A native (TARGET=cooja) node with late rtimers: one that falls due while an
# rtimer callback busy-waits, and two set to a time that has passed.  node.c
# is a verbatim copy of Contiki-NG's
# tests/07-simulation-base/code-cooja-rtimer-late/node.c (contiki-ng#3353).
# Built and run by tools/check-native-rtimer.sh:
#   make TARGET=cooja CONTIKI=... node.cooja
CONTIKI_PROJECT = node
all: $(CONTIKI_PROJECT)

MAKE_MAC = MAKE_MAC_NULLMAC
MAKE_NET = MAKE_NET_NULLNET

CONTIKI ?= ../../../../contiki-ng
include $(CONTIKI)/Makefile.include
