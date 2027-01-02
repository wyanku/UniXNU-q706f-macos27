// SPDX-License-Identifier: BSD-2-Clause-Patent
// The Apple80211 request handler (PipaAirport.cpp) between the interface (Q706fEthernet.cpp) and the radio (PipaWifiPcie.cpp).
// Zero __attribute__((weak_import)) declarations for arm64e XnuPrelink safety.
#ifndef PIPA_AIRPORT_H
#define PIPA_AIRPORT_H
#include <stdint.h>
#define PIPA_SIOCSA80211 0x802869c8UL   // _IOW('i', 200, struct apple80211req)
#define PIPA_SIOCGA80211 0xc02869c9UL   // _IOWR('i', 201, struct apple80211req)
#ifdef __cplusplus
extern "C" {
#endif
struct nw_wifi_status;
// PipaAirport.cpp: requests (the result is an errno) ...
int pipa_airport_ioctl(unsigned long cmd, void *arg);
int pipa_airport_request(unsigned long cmd, void *req, void *buffer, uint32_t capacity);
// ... and the module's events.
void pipa_airport_start(unsigned autoJoin);
int pipa_airport_user_join(void);      // the daemon joined or left by request
void pipa_airport_history(void);        // log the first radio requests
int pipa_airport_link_hidden(void);    // left or switched off: the module's link is not reported
void pipa_airport_scan_done(void);
void pipa_airport_connect_done(int result);
void pipa_airport_link_lost(int reason);
void pipa_airport_link_update(const struct nw_wifi_status *status);
void pipa_airport_tick(void);
// PipaWifiPcie.cpp
void pipa_wifi_wake(void);
void pipa_wifi_airport_link_down(void);
// Q706fEthernet.cpp: the interface's BSD name; 0 until the network configuration has named it.
int pipa_eth_ifname(char name[16]);
#ifdef __cplusplus
}
#endif
#endif
