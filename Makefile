CONTIKI_PROJECT = udp-client udp-server
PROJECT_SOURCEFILES += ota-metadata.c
all: $(CONTIKI_PROJECT)

CONTIKI=../../contiki-ng
include $(CONTIKI)/Makefile.include
