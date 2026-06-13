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

static volatile bool first_block_received = false;
static uint16_t expected_block_id = 0;
static uint32_t received_bytes = 0;

static ota_boot_metadata_t boot_metadata = {
  .magic = OTA_IMAGE_MAGIC,
  .active_slot = OTA_SLOT_A,
  .candidate_slot = OTA_SLOT_NONE,
  .state_a = OTA_IMAGE_STATE_CONFIRMED,
  .state_b = OTA_IMAGE_STATE_EMPTY,
};

PROCESS(udp_client_process, "UDP client");
AUTOSTART_PROCESSES(&udp_client_process);

/* Simple XOR checksum implementation */
static uint16_t calculate_checksum(const uint8_t *payload, uint16_t len) {
  uint16_t sum = 0;
  for(uint16_t i = 0; i < len; i++) {
    sum ^= payload[i];
  }
  return sum;
}

/* Iterative CRC32 calculator to compute slot-b.bin checksum from CFS */
static uint32_t calculate_file_crc32(const char *filename) {
  int fd = cfs_open(filename, CFS_READ);
  if(fd < 0) {
    LOG_ERR("CRC Calc: Failed to open %s\n", filename);
    return 0;
  }
  uint32_t crc = 0xFFFFFFFFu;
  static uint8_t buf[64];
  int len;
  while((len = cfs_read(fd, buf, sizeof(buf))) > 0) {
    for(int i = 0; i < len; i++) {
      crc ^= buf[i];
      for(int bit = 0; bit < 8; bit++) {
        if(crc & 1u) {
          crc = (crc >> 1) ^ 0xEDB88320u;
        } else {
          crc >>= 1;
        }
      }
    }
  }
  cfs_close(fd);
  return ~crc;
}

/* Helper function to send ACK */
static void send_ack(const uip_ipaddr_t *dest, uint16_t block_id, uint8_t status) {
  ota_ack_t ack;
  ack.block_id = block_id;
  ack.status = status;
  LOG_INFO("Sending ACK for block %u (status=%d)\n", block_id, status);
  simple_udp_sendto(&udp_conn, &ack, sizeof(ack), dest);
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

  if(node_id != 2) {
    // Forwarder node ignores application callback (should only route network packets)
    return;
  }

  if(datalen == sizeof(ota_packet_t)) {
    ota_packet_t packet;
    memcpy(&packet, &data[0], sizeof(ota_packet_t));

    /* Checksum verification */
    uint16_t computed_checksum = calculate_checksum(packet.payload, packet.data_len);
    if(computed_checksum != packet.checksum) {
      LOG_ERR("Checksum mismatch for block %u: got 0x%04X, expected 0x%04X. Dropping.\n",
              packet.block_id, computed_checksum, packet.checksum);
      return; // Silently drop to force sender timeout and retry
    }

    LOG_INFO("Received block %u (len=%u, checksum=0x%04X)\n", 
             packet.block_id, packet.data_len, packet.checksum);

    if(!first_block_received) {
      first_block_received = true;
      process_poll(&udp_client_process); // Wake up to stop OTA_REQ timer
    }

    if(packet.block_id == expected_block_id) {
      if(packet.data_len > 0) {
        if(packet.block_id == 0) {
          cfs_remove("slot-b.bin");
          received_bytes = 0;
        }

        int fd = cfs_open("slot-b.bin", CFS_WRITE);
        if(fd >= 0) {
          cfs_seek(fd, (uint32_t)packet.block_id * 64, CFS_SEEK_SET);
          int written = cfs_write(fd, packet.payload, packet.data_len);
          cfs_close(fd);

          if(written != packet.data_len) {
            LOG_ERR("Failed writing block %u to CFS\n", packet.block_id);
            return; // Silently drop
          }
          received_bytes += written;
          LOG_INFO("Stored block %u in CFS. Total bytes: %lu\n", packet.block_id, (unsigned long)received_bytes);
        } else {
          LOG_ERR("Failed opening CFS file for block %u\n", packet.block_id);
          return;
        }
      } else {
        LOG_INFO("EOF block received. Firmware download complete!\n");
        
        /* Compute iterative CRC32 of slot-b.bin */
        uint32_t computed_crc = calculate_file_crc32("slot-b.bin");
        LOG_INFO("Computed CRC32 of slot-b.bin: 0x%08lX\n", (unsigned long)computed_crc);

        /* Stage Slot B for activation */
        uint32_t fake_version = 2;
        if(ota_metadata_mark_verified(&boot_metadata, OTA_SLOT_B,
                                      fake_version, received_bytes, computed_crc) &&
           ota_metadata_stage_verified_image(&boot_metadata, OTA_SLOT_B)) {
          LOG_INFO("OTA metadata updated: slot B staged for activation\n");
        } else {
          LOG_ERR("Failed updating boot metadata for Slot B!\n");
        }
      }

      send_ack(sender_addr, packet.block_id, 0);
      expected_block_id++;

    } else if(packet.block_id < expected_block_id) {
      LOG_INFO("Duplicate block %u received (expected %u). Resending ACK.\n", 
               packet.block_id, expected_block_id);
      send_ack(sender_addr, packet.block_id, 0);
    } else {
      LOG_WARN("Out-of-order block %u received (expected %u). Ignoring.\n", 
               packet.block_id, expected_block_id);
    }
  } else {
    LOG_WARN("Received packet with unexpected size: %u bytes\n", datalen);
  }
}

PROCESS_THREAD(udp_client_process, ev, data)
{
  static struct etimer handshake_timer;

  PROCESS_BEGIN();

  /* Initialize UDP connection */
  simple_udp_register(&udp_conn, UDP_CLIENT_PORT, NULL,
                      UDP_SERVER_PORT, udp_rx_callback);

  if(node_id != 2) {
    LOG_INFO("Node %u: router mode active (acting as transparent forwarder)\n", node_id);
    while(1) {
      PROCESS_YIELD();
    }
  }

  LOG_INFO("Node %u: receiver mode active.\n", node_id);

  /* Handshake loop: periodically request OTA until first block is received */
  etimer_set(&handshake_timer, CLOCK_SECOND * 5);
  while(!first_block_received) {
    PROCESS_WAIT_EVENT();

    if(ev == PROCESS_EVENT_TIMER && data == &handshake_timer) {
      if(NETSTACK_ROUTING.node_is_reachable() &&
         NETSTACK_ROUTING.get_root_ipaddr(&dest_ipaddr)) {
        LOG_INFO("Sending OTA_REQ handshake to server: ");
        LOG_INFO_6ADDR(&dest_ipaddr);
        LOG_INFO_("\n");
        simple_udp_sendto(&udp_conn, "OTA_REQ", 7, &dest_ipaddr);
      } else {
        LOG_INFO("RPL network not ready yet...\n");
      }
      etimer_reset(&handshake_timer);
    } else if(ev == PROCESS_EVENT_POLL) {
      if(first_block_received) {
        LOG_INFO("Handshake complete. Client receiving blocks.\n");
        etimer_stop(&handshake_timer);
        break;
      }
    }
  }

  /* Node 2 has finished or is processing OTA in callbacks.
     Yield process thread so callbacks continue to receive UDP packets. */
  while(1) {
    PROCESS_YIELD();
  }

  PROCESS_END();
}
