/*
 * AquaSensys v4: serial link between the Monitor Board (ESP32) and the
 * Control Board, C1 or C3 (STM32G031). Shared by both firmwares and the host tests.
 *
 * Frame, little-endian, 115200 8N1:
 *   A5 5A | version | type | length | seq(2) | session(4) | payload | crc(2)
 * CRC-16/IBM-3740 (CCITT-FALSE) over everything between the sync and the CRC.
 *
 * Rules that keep the motor safe:
 *  - The ESP32 picks a random non-zero session at HELLO. The C3 ignores every
 *    other message from another session, except STOP_NOW, which it always obeys.
 *  - Neither side ever stores a START. It carries a number that must grow
 *    within the session, so a repeated or late one cannot start the motor.
 *  - One firmware runs on the C1 and on the C3. A jumper tells it which board it
 *    is on, INFO carries the answer, and both ends hold the parameters to that
 *    board's limits. In here and in the code, "the C3" is the Control Board,
 *    whichever it is, unless the C1 is named too.
 *  - Silence longer than AQS_LINK_TIMEOUT_MS stops the motor on both sides.
 */
#ifndef AQS_LINK_H
#define AQS_LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AQS_LINK_VERSION        1u
#define AQS_LINK_BAUD           115200u
#define AQS_LINK_SYNC0          0xA5u
#define AQS_LINK_SYNC1          0x5Au
#define AQS_LINK_HEADER         11u     /* sync .. session */
#define AQS_LINK_MAX_PAYLOAD    64u
#define AQS_LINK_MAX_FRAME      (AQS_LINK_HEADER + AQS_LINK_MAX_PAYLOAD + 2u)

#define AQS_HEARTBEAT_MS        50u     /* ESP32 -> C3 heartbeat, C3 -> ESP32 status */
#define AQS_TELEMETRY_MS        200u
#define AQS_LINK_TIMEOUT_MS     300u

typedef enum {
    /* ESP32 -> C3 */
    AQS_MSG_HELLO       = 0x01, /* opens a session; only accepted with the motor stopped */
    AQS_MSG_HEARTBEAT   = 0x02,
    AQS_MSG_PARAMS      = 0x03, /* aqs_params_t; only accepted with the motor stopped */
    AQS_MSG_START       = 0x04, /* u32 start number, strictly increasing in a session */
    AQS_MSG_STOP        = 0x05, /* normal stop: gates take over, relays open, gates off */
    AQS_MSG_STOP_NOW    = 0x06, /* everything off at once */
    AQS_MSG_CLEAR_FAULT = 0x07,
    /* C3 -> ESP32 */
    AQS_MSG_INFO        = 0x81, /* aqs_info_t, answers HELLO */
    AQS_MSG_ACK         = 0x82, /* u8 type, u8 result, u16 seq of the message answered */
    AQS_MSG_STATUS      = 0x83, /* aqs_status_t */
    AQS_MSG_TELEMETRY   = 0x84, /* aqs_telemetry_t */
} aqs_msg_type_t;

typedef enum {
    AQS_ACK_OK = 0,
    AQS_ACK_BAD_STATE = 1,      /* not possible in the present state */
    AQS_ACK_BAD_VALUE = 2,      /* a parameter is out of range */
    AQS_ACK_NOT_READY = 3,      /* no parameters yet, or the mains is not valid */
    AQS_ACK_OLD_START = 4,      /* start number already used */
} aqs_ack_t;

typedef enum {
    AQS_STATE_IDLE = 0,
    AQS_STATE_PRECHECK = 1,     /* checking phases, sensors and zero current */
    AQS_STATE_RAMP = 2,
    AQS_STATE_FULL = 3,         /* triacs fully on, waiting for the current to settle */
    AQS_STATE_BYPASS_CLOSE = 4, /* relays closing, triacs still on */
    AQS_STATE_RUN = 5,          /* relays only */
    AQS_STATE_BYPASS_OPEN = 6,  /* triacs on again, relays opening */
    AQS_STATE_VERIFY_OFF = 7,   /* everything off, checking the current is gone */
    AQS_STATE_FAULT = 8,
} aqs_state_t;

/* Fault bits, latched by the C3 until CLEAR_FAULT */
enum {
    AQS_FAULT_LINK          = 1u << 0,  /* the ESP32 went silent with the motor on */
    AQS_FAULT_ENABLE_LOST   = 1u << 1,  /* ENABLE dropped without a stop command */
    AQS_FAULT_PHASE_LOSS    = 1u << 2,  /* a supply phase is missing */
    AQS_FAULT_VOLTAGE       = 1u << 3,  /* a phase is outside the voltage limits */
    AQS_FAULT_SEQUENCE      = 1u << 4,  /* phase order is not the configured one */
    AQS_FAULT_OVERLOAD      = 1u << 5,  /* I2t overload */
    AQS_FAULT_LOCKED_ROTOR  = 1u << 6,
    AQS_FAULT_IMBALANCE     = 1u << 7,
    AQS_FAULT_RAMP_TIMEOUT  = 1u << 8,  /* did not reach full speed in time */
    AQS_FAULT_BYPASS        = 1u << 9,  /* a phase has no current on the relays */
    AQS_FAULT_CURRENT_OFF   = 1u << 10, /* current with everything off: welded relay or shorted triac */
    AQS_FAULT_SENSOR        = 1u << 11, /* current sensor out of range or ADC stopped */
    AQS_FAULT_NO_MOTOR      = 1u << 12, /* no current during the ramp */
    AQS_FAULT_INTERNAL      = 1u << 13, /* watchdog reset, or the control loop stopped */
};

/* aqs_status_t.flags */
enum {
    AQS_FLAG_ENABLE     = 1u << 0,  /* the ENABLE line reads high at the C3 */
    AQS_FLAG_PARAMS     = 1u << 1,  /* parameters received in this session */
    AQS_FLAG_MAINS_OK   = 1u << 2,  /* all phases present, locked, in the right order */
    AQS_FLAG_REVERSED   = 1u << 3,  /* phase order is L1-L3-L2 */
    AQS_FLAG_BYPASS     = 1u << 4,  /* relays commanded; there is no contact feedback */
    AQS_FLAG_GATES      = 1u << 5,  /* triacs commanded */
};

/* Motor and board parameters. The ESP32 owns them (config.json) and sends them
 * in every session: the C3 stores nothing. */
typedef struct {
    uint16_t ramp_time_ms;          /* from the start angle to full conduction */
    uint16_t ramp_max_ms;           /* hard limit for ramp + settling */
    uint8_t  start_angle_deg;       /* first firing angle: higher = softer */
    uint8_t  phase_order;           /* 0 = either, 1 = L1-L2-L3, 2 = L1-L3-L2 */
    uint16_t motor_current_cA;      /* rated current per phase, 0.01 A */
    uint16_t ramp_limit_cA;         /* the ramp waits above this current; 0 = no limit */
    uint8_t  overload_class_s;      /* seconds at 6x the rated current before tripping */
    uint8_t  imbalance_pct;         /* largest deviation from the mean, %; 0 = off */
    uint16_t min_current_cA;        /* below this a phase carries no current */
    uint16_t voltage_min_V;         /* phase to neutral */
    uint16_t voltage_max_V;
    uint16_t sensor_mV_per_A_x100;  /* at the ADC, must be one of the board's own (aqs_board_t) */
    uint16_t sensor_range_cA;       /* sensor limit, peak */
    uint16_t voltage_gain_permille; /* 1000 = nominal ZMPT101K + 750 ohm */
    int16_t  phase_shift_cdeg;      /* lag of the voltage sensing chain, 0.01 deg */
} aqs_params_t;
#define AQS_PARAMS_SIZE 26u

typedef struct {
    uint8_t  fw_major, fw_minor, fw_patch;
    uint8_t  board;                 /* AQS_BOARD_..., from the jumper */
    uint32_t reset_flags;           /* RCC_CSR reset bits */
} aqs_info_t;
#define AQS_INFO_SIZE 8u
#define AQS_BOARD_UNKNOWN 0u        /* no jumper, or one that does not fit the board */
#define AQS_BOARD_C1      1u        /* single phase, 16 A */
#define AQS_BOARD_C3      3u        /* three phases, 5 A */

/* What differs between the boards */
typedef struct {
    uint8_t  id;
    uint8_t  phases;
    uint16_t motor_min_cA, motor_max_cA;
    uint16_t min_current_cA;        /* smallest current told apart from noise */
    struct { uint16_t mV_per_A_x100, range_cA; } sensor[2];     /* the parts that may be fitted */
} aqs_board_t;

typedef struct {
    uint8_t  state;                 /* aqs_state_t */
    uint8_t  flags;
    uint16_t faults;
    uint16_t heartbeat_echo;        /* seq of the last heartbeat accepted */
    uint32_t start_number;          /* last START accepted */
    uint8_t  firing_angle_deg;
} aqs_status_t;
#define AQS_STATUS_SIZE 11u

typedef struct {
    uint16_t voltage_dV[3];         /* phase to neutral, RMS, 0.1 V */
    uint16_t current_cA[3];         /* RMS, 0.01 A */
    uint16_t peak_cA[3];
    uint16_t frequency_cHz;
    uint8_t  overload_pct;          /* 100 = trips */
    uint16_t vdda_mV;
    int16_t  board_temp_dC;         /* Control Board, by the relays, 0.1 C */
    uint32_t uptime_s;
} aqs_telemetry_t;
#define AQS_TELEMETRY_SIZE 29u
#define AQS_TEMP_NONE INT16_MIN     /* no reading: sensor open, shorted or not fitted */

typedef struct {
    uint8_t  type;
    uint8_t  length;
    uint16_t seq;
    uint32_t session;
    uint8_t  payload[AQS_LINK_MAX_PAYLOAD];
} aqs_frame_t;

typedef struct {
    uint8_t  buf[AQS_LINK_MAX_FRAME];
    uint8_t  fill;
    uint32_t bad_frames;
} aqs_parser_t;

uint16_t aqs_crc16(const uint8_t *data, size_t len);

/* Builds a frame in out (AQS_LINK_MAX_FRAME bytes). Returns its size, 0 if the
 * payload is too long. */
size_t aqs_frame_encode(uint8_t *out, uint8_t type, uint16_t seq, uint32_t session,
                        const uint8_t *payload, uint8_t length);

/* Feeds one byte. Returns true when it completes a valid frame, copied to out. */
bool aqs_parser_feed(aqs_parser_t *p, uint8_t byte, aqs_frame_t *out);

const aqs_board_t *aqs_board(uint8_t id);       /* NULL when unknown */
void aqs_params_default(aqs_params_t *p, uint8_t board);
bool aqs_params_valid(const aqs_params_t *p, uint8_t board);

uint8_t aqs_params_pack(const aqs_params_t *p, uint8_t *b);
bool    aqs_params_unpack(aqs_params_t *p, const uint8_t *b, uint8_t len);
uint8_t aqs_info_pack(const aqs_info_t *p, uint8_t *b);
bool    aqs_info_unpack(aqs_info_t *p, const uint8_t *b, uint8_t len);
uint8_t aqs_status_pack(const aqs_status_t *p, uint8_t *b);
bool    aqs_status_unpack(aqs_status_t *p, const uint8_t *b, uint8_t len);
uint8_t aqs_telemetry_pack(const aqs_telemetry_t *p, uint8_t *b);
bool    aqs_telemetry_unpack(aqs_telemetry_t *p, const uint8_t *b, uint8_t len);

#ifdef __cplusplus
}
#endif
#endif
