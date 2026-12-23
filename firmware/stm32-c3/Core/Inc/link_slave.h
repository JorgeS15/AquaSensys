/* C3 end of the serial link: sessions, commands, status and telemetry. */
#ifndef LINK_SLAVE_H
#define LINK_SLAVE_H

#include "aqs_link.h"
#include "soft_starter.h"

typedef void (*link_tx_fn)(const uint8_t *data, size_t len);

typedef struct {
    soft_starter_t *ss;
    link_tx_fn   tx;
    aqs_info_t   info;
    aqs_parser_t parser;
    uint32_t     session;           /* 0 = none */
    uint32_t     last_heartbeat_ms;
    uint32_t     last_status_ms, last_telemetry_ms;
    uint32_t     start_number;
    uint16_t     heartbeat_seq;
    uint16_t     seq;
    bool         have_params;
    bool         enable;
} link_slave_t;

void link_slave_init(link_slave_t *l, soft_starter_t *ss, link_tx_fn tx, const aqs_info_t *info);
void link_slave_rx(link_slave_t *l, uint8_t byte, uint32_t now_ms);
void link_slave_tick(link_slave_t *l, bool enable, const pm_result_t *meas, uint32_t now_ms);
bool link_slave_ok(const link_slave_t *l);

#endif
