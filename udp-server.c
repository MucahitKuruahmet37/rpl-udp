#include "contiki.h"
#include "net/routing/routing.h"
#include "net/netstack.h"
#include "net/ipv6/simple-udp.h"
#include "storage/cfs/cfs.h"
#include "sys/log.h"
#include "sys/node-id.h"
#include "ota-metadata.h"

#include <string.h>
#include <stdbool.h>

#define LOG_MODULE "App"
#define LOG_LEVEL LOG_LEVEL_INFO

#define UDP_CLIENT_PORT	8765
#define UDP_SERVER_PORT	5678
#define MAX_RETRANSMITS 5

typedef struct {
  uint16_t block_id;    // Sequence number of the block
  uint16_t data_len;    // Length of the payload in bytes
  uint16_t checksum;    // Simple XOR checksum for integrity
  uint8_t payload[64];  // Data chunk
} ota_packet_t;

typedef struct {
  uint16_t block_id;    // Sequence number of the block
  uint8_t status;       // 0 for success, non-zero for error
} ota_ack_t;

static struct simple_udp_connection udp_conn;
static uip_ipaddr_t dest_ipaddr;

static volatile bool client_ready = false;
static volatile bool ack_received = false;
static uint16_t current_block_id = 0;
static uint32_t firmware_size = 0;
static uint16_t total_blocks = 0;

PROCESS(udp_server_process, "UDP server");
AUTOSTART_PROCESSES(&udp_server_process);

/* Simple XOR checksum implementation */
static uint16_t calculate_checksum(const uint8_t *payload, uint16_t len) {
  uint16_t sum = 0;
  for(uint16_t i = 0; i < len; i++) {
    sum ^= payload[i];
  }
  return sum;
}

/* Helper function to send the current block to the receiver */
static void send_current_block(void) {
  static ota_packet_t packet;
  memset(&packet, 0, sizeof(packet));
  packet.block_id = current_block_id;

  if(current_block_id < total_blocks) {
    int fd = cfs_open("new-firmware.z1", CFS_READ);
    if(fd >= 0) {
      cfs_seek(fd, (uint32_t)current_block_id * 64, CFS_SEEK_SET);
      int len = cfs_read(fd, packet.payload, 64);
      cfs_close(fd);

      if(len > 0) {
        packet.data_len = len;
        packet.checksum = calculate_checksum(packet.payload, len);
        LOG_INFO("Sending block %u/%u (len=%d, checksum=0x%04X)\n", 
                 current_block_id + 1, total_blocks, len, packet.checksum);
      } else {
        // Fallback EOF if read fails
        packet.data_len = 0;
        packet.checksum = 0;
        LOG_WARN("File read failed or EOF early. Sending EOF.\n");
      }
    } else {
      LOG_ERR("Failed to open firmware file for sending block %u\n", current_block_id);
      packet.data_len = 0;
      packet.checksum = 0;
    }
  } else {
    // EOF block: data_len = 0, checksum = 0
    packet.data_len = 0;
    packet.checksum = 0;
    LOG_INFO("Sending EOF block %u\n", current_block_id);
  }

  simple_udp_sendto(&udp_conn, &packet, sizeof(packet), &dest_ipaddr);
}

/* Callback function invoked upon receiving a UDP packet */
static void udp_rx_callback(struct simple_udp_connection *c,
         const uip_ipaddr_t *sender_addr,
         uint16_t sender_port,
         const uip_ipaddr_t *receiver_addr,
         uint16_t receiver_port,
         const uint8_t *data,
         uint16_t datalen)
{
  (void)c;
  (void)sender_port;
  (void)receiver_addr;
  (void)receiver_port;

  if(datalen == 7 && memcmp(data, "OTA_REQ", 7) == 0) {
    if(!client_ready) {
      uip_ipaddr_copy(&dest_ipaddr, sender_addr);
      client_ready = true;
      LOG_INFO("Received OTA_REQ handshake. Client IP set to: ");
      LOG_INFO_6ADDR(sender_addr);
      LOG_INFO_("\n");
      process_poll(&udp_server_process);
    }
  } else if(datalen == sizeof(ota_ack_t)) {
    ota_ack_t ack;
    memcpy(&ack, &data[0], sizeof(ota_ack_t));
    if(ack.block_id == current_block_id && ack.status == 0) {
      LOG_INFO("Received valid ACK for block %u\n", ack.block_id);
      ack_received = true;
      process_poll(&udp_server_process);
    } else {
      LOG_WARN("Received unexpected ACK: block %u, status %u (expected block %u)\n", 
               ack.block_id, ack.status, current_block_id);
    }
  } else {
    LOG_WARN("Received packet with unexpected size: %u bytes\n", datalen);
  }
}

PROCESS_THREAD(udp_server_process, ev, data)
{
  static struct etimer timeout_timer;
  static uint8_t retransmit_count = 0;

  PROCESS_BEGIN();

  /* Initialize DAG root */
  NETSTACK_ROUTING.root_start();

  /* Initialize UDP connection */
  simple_udp_register(&udp_conn, UDP_SERVER_PORT, NULL,
                      UDP_CLIENT_PORT, udp_rx_callback);

  LOG_INFO("Node %u: server mode active (acting as RPL Root).\n", node_id);

  /* Wait for OTA_REQ handshake from client */
  while(!client_ready) {
    PROCESS_YIELD();
  }

  /* Check firmware file size in CFS */
  int fd = cfs_open("new-firmware.z1", CFS_READ);
  if(fd >= 0) {
    firmware_size = cfs_seek(fd, 0, CFS_SEEK_END);
    cfs_close(fd);
    LOG_INFO("Found firmware size: %lu bytes\n", (unsigned long)firmware_size);
  } else {
    LOG_ERR("Could not open new-firmware.z1 in CFS! Aborting.\n");
    PROCESS_EXIT();
  }

  total_blocks = (firmware_size + 63) / 64;
  LOG_INFO("Starting OTA dissemination. Total blocks: %u\n", total_blocks);

  /* Dissemination Loop (Stop-and-Wait) */
  current_block_id = 0;
  retransmit_count = 0;

  while(current_block_id <= total_blocks) {
    ack_received = false;
    send_current_block();

    etimer_set(&timeout_timer, CLOCK_SECOND * 2);

    while(!ack_received) {
      PROCESS_WAIT_EVENT();
      if(ev == PROCESS_EVENT_TIMER && data == &timeout_timer) {
        LOG_WARN("ACK timeout for block %u. Retrying...\n", current_block_id);
        retransmit_count++;
        if(retransmit_count > MAX_RETRANSMITS) {
          LOG_ERR("Max retransmissions (%u) exceeded for block %u. Aborting OTA.\n", 
                  MAX_RETRANSMITS, current_block_id);
          PROCESS_EXIT();
        }
        send_current_block();
        etimer_set(&timeout_timer, CLOCK_SECOND * 2);
      } else if(ev == PROCESS_EVENT_POLL) {
        if(ack_received) {
          current_block_id++;
          retransmit_count = 0;
          break;
        }
      }
    }
  }

  LOG_INFO("OTA Firmware Transfer completed successfully!\n");

  PROCESS_END();
}
