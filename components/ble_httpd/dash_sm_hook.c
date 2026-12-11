// Link-time hooks into the NimBLE host for the dashboard pairing gate
// (dash_auth.cpp). Linked with -Wl,--wrap=ble_sm_create_chan,
// --wrap=ble_gap_security_initiate and --wrap=ble_gap_pair_initiate
// (CMakeLists.txt; check_sm_wrap.py fails the build if a wrap is not in
// effect).
//
// ble_hs_conn.c creates every connection's SM channel through
// ble_sm_create_chan(); the wrapper puts sm_rx_hook in front of the real
// ble_sm_rx. NimBLE builds the Pairing Response from the global
// ble_hs_cfg synchronously inside that rx call on the host task, so
// nbp_dash_sm_pre() can answer a peripheral-role Pairing Request with the
// dashboard's settings (DisplayOnly) while central-role pairing keeps
// ble_backend's KEYBOARD_ONLY. The two initiate wrappers serialise
// central-side pairing starts from other tasks against that window.

#include "sdkconfig.h"

#ifdef CONFIG_NBP_BLE_HTTPD

#include "host/ble_hs.h"
#include "ble_l2cap_priv.h"
#include "os/os_mbuf.h"

int nbp_dash_sm_pre(uint16_t conn_handle, const uint8_t *pdu, size_t len);
void nbp_dash_sm_post(void);
void nbp_dash_initiate_lock(void);
void nbp_dash_initiate_unlock(void);

struct ble_l2cap_chan *__real_ble_sm_create_chan(uint16_t conn_handle);
int __real_ble_gap_security_initiate(uint16_t conn_handle);
int __real_ble_gap_pair_initiate(uint16_t conn_handle);

static ble_l2cap_rx_fn *s_real_rx;

static int sm_rx_hook(struct ble_l2cap_chan *chan, struct os_mbuf **om) {
  uint8_t pdu[7];
  int len = OS_MBUF_PKTLEN(*om);
  if (len > (int)sizeof(pdu)) len = sizeof(pdu);
  if (len > 0 && os_mbuf_copydata(*om, 0, len, pdu) != 0) len = 0;
  int v = nbp_dash_sm_pre(chan->conn_handle, pdu, (size_t)len);
  if (v < 0) return 0;  // refused; the link is being terminated
  int rc = s_real_rx(chan, om);
  if (v > 0) nbp_dash_sm_post();
  return rc;
}

struct ble_l2cap_chan *__wrap_ble_sm_create_chan(uint16_t conn_handle) {
  struct ble_l2cap_chan *chan = __real_ble_sm_create_chan(conn_handle);
  if (chan != NULL && chan->rx_fn != NULL && chan->rx_fn != sm_rx_hook) {
    s_real_rx = chan->rx_fn;
    chan->rx_fn = sm_rx_hook;
  }
  return chan;
}

int __wrap_ble_gap_security_initiate(uint16_t conn_handle) {
  nbp_dash_initiate_lock();
  int rc = __real_ble_gap_security_initiate(conn_handle);
  nbp_dash_initiate_unlock();
  return rc;
}

int __wrap_ble_gap_pair_initiate(uint16_t conn_handle) {
  nbp_dash_initiate_lock();
  int rc = __real_ble_gap_pair_initiate(conn_handle);
  nbp_dash_initiate_unlock();
  return rc;
}

#endif  // CONFIG_NBP_BLE_HTTPD
