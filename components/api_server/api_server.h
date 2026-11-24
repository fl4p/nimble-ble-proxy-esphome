// Plaintext aioesphomeapi server. Up to NBP_API_MAX_CLIENTS clients. Spins a
// FreeRTOS task that owns the listening socket and per-connection
// handlers; main just calls start() once after wifi is up.

#pragma once

#include <cstddef>
#include <cstdint>

namespace api_server {

// Spawn the listener task. Idempotent — second call is a no-op.
void start();

// Async send entry point for ble_backend (called from NimBLE host task,
// timer tasks, etc.). Acquires the TX mutex internally, asks `encode`
// to write the payload starting at the caller-supplied buffer, then
// frames it and copies it into every client's TX ring; a sender task puts
// it on the wire. Never does socket I/O. Only a client's own connection
// task waits (bounded by the 20 s send deadline), and only for that
// client's ring; it then calls `encode` again, so `encode` must be a pure
// function of ctx. Every other caller (NimBLE host task, timers, the advert
// flush task, other clients' tasks) only copies.
//
// `encode` returns the number of bytes written (0 → drop the message).
// Returns true if the frame was queued for at least one client; false if
// there is no client, or it was dropped (advert or notification, ring full)
// or the client was reaped (other frame, ring full). Callers should not
// retry from a callback hot path.
using EncodeFn = size_t (*)(void *ctx, uint8_t *buf, size_t cap);
bool send_async(uint16_t msg_type, EncodeFn encode, void *ctx);

// Targeted variant: send only to the API client with this id (the
// monotonic id api_server assigns each accepted connection and passes to
// bt_handlers as Context::client_id). Returns false — without encoding —
// if that client is no longer connected, closing or reaped, so a late BLE
// callback for a client that left is dropped instead of reaching whoever
// got its fd. Returns true once the frame is queued in the client's ring
// (not when it is on the wire); false if it did not fit: a GATT
// notification is then dropped and the client kept, any other frame reaps
// the client.
bool send_to(uint32_t client_id, uint16_t msg_type, EncodeFn encode, void *ctx);

// Runtime client limit, 1..proxy::MAX_API_CLIENTS. set_client_limit
// clamps and applies to the next accept; lowering it never closes a
// connected client, further ones are refused until fewer are connected.
// Returns the value in effect.
uint8_t client_limit();
uint8_t set_client_limit(uint8_t n);
// Clients connected now.
uint8_t client_count();

// True while a client is connected. Cheap, lock-free check for
// callbacks to bail out early before doing real work.
bool has_active_client();

// IPv4 address (network order) the API client `client_id` connected from.
// False if that client is gone. Loopback for the dashboard's /api bridge.
bool client_peer_ip(uint32_t client_id, uint32_t *ip_out);

// Transmit bookkeeping for /stats.json. Heap figures are the bytes lwIP
// holds for a client's unsent + unacked segments (NBP_API_CLIENT_TXQ_CAP),
// measured at the sender's last look; ring figures are bytes waiting in
// the client's TX ring (NBP_API_CLIENT_TX_RING).
struct TxqClient {
  uint32_t id;
  int fd;             // server-side socket (self-tests: fd reuse)
  uint32_t last;      // lwIP queue heap at the last look
  uint32_t max;       // its high-water mark this connection
  uint32_t ring;      // bytes in the ring now
  uint32_t ring_max;  // ring high-water mark this connection
  bool congested;     // api_tx cannot move its ring into lwIP right now
  uint32_t notify_drops;  // notifications dropped this connection
};
struct TxqStats {
  uint32_t cap;        // 0 = no cap
  uint32_t ring_size;  // per-client ring bytes
  uint32_t max_all;    // lwIP queue high-water mark since boot, all clients
  uint32_t drops;      // advert batches dropped: ring (half) full
  uint32_t notify_drops; // notifications dropped: ring at the notify limit
  uint32_t ctrl_reserve; // ring bytes notifications leave for control frames
  uint32_t ring_reaps; // clients reaped: a frame that must not be lost did not fit
  uint32_t reaps;      // clients reaped: queued data not moving for 20 s
  uint32_t refused;    // connections refused: all client slots taken
  uint32_t frames;     // frames queued since boot
  uint32_t sends;      // sendmsg calls that moved bytes (frames/sends = coalescing)
  uint32_t bytes;      // bytes moved into lwIP
  uint32_t enq_us_max; // longest send_async/send_to that did not wait for room
  bool busy;           // always false (kept for the api_txq_busy field)
  uint32_t tx_stack_free; // api_tx stack high-water: bytes never used
  uint8_t n_clients;
  TxqClient clients[8];
};
TxqStats txq_stats();

// esp_timer_get_time() of the last frame from an API session that reached us
// over the STA uplink (not loopback, not the SoftAP subnet), is still open and
// has been open for at least `min_age_us`; 0 if none. A client that keeps
// reconnecting never qualifies, so its handshakes can't pass for uplink health.
int64_t stable_rx_us(int64_t min_age_us);

}  // namespace api_server
