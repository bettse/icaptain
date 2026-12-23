// iCaptain: iClicker receiver and base station for Flipper Zero. A homage to iSkipper.
//
// Uses the CC1101's packet engine (not the async path the stock Sub-GHz app
// uses) because the iClicker runs at ~152 kbps.
//
// On air, remote to base:  [AA preamble] 85 85 85 | E0 E1 E2 E3 | checksum
// The CC1101 sync word is 2 bytes, so we sync on 85 85 and receive 6 bytes:
// the third 85 followed by the 5 byte packet.

#include <furi.h>
#include <furi_hal.h>
#include <gui/gui.h>
#include <gui/view_dispatcher.h>
#include <gui/modules/text_input.h>
#include <gui/modules/variable_item_list.h>
#include <input/input.h>
#include <storage/storage.h>
#include <flipper_format/flipper_format.h>
#include <notification/notification_messages.h>
#include <cc1101_regs.h>

#define TAG "iCaptain"

#define SETTINGS_PATH    APP_DATA_PATH("settings.conf")
#define SETTINGS_HEADER  "iCaptain settings"
#define SETTINGS_VERSION 1
#define WELCOME_LEN      8
#define WELCOME_DEFAULT  "ICAPTAIN"

typedef enum {
    ICaptainViewMain,
    ICaptainViewSettings,
    ICaptainViewTextInput,
} ICaptainView;

#define RX_LEN      6 // third sync byte + 5 byte packet
#define RX_LEN_NUM  16 // numeric answers are 12 bytes; capture a few extra
#define RX_LEN_LONG 19 // short answers are 15 bytes; capture a few extra
#define RX_FIFO_MAX (RX_LEN_LONG + 2) // CC1101 appends RSSI and LQI
#define TX_MAX      20
#define WELCOME_MS  1000
#define REPEAT_MS   300
#define HISTORY_LEN 3
#define VOTERS_MAX  256 // remotes remembered for the tally
#define POLL_MS     2

typedef struct {
    const char* name;
    uint32_t remote_tx; // Hz, remote -> base
    uint32_t base_tx; // Hz, base -> remote
} IClickerChannel;

// From iSkipper's iClickerChannels.h
static const IClickerChannel channels[] = {
    {"AA", 917000000, 903500000}, {"AB", 913000000, 904500000},
    {"AC", 914000000, 906000000}, {"AD", 915000000, 907500000},
    {"BA", 916000000, 908500000}, {"BB", 919000000, 910000000},
    {"BC", 920000000, 911500000}, {"BD", 921000000, 912500000},
    {"CA", 922000000, 914000000}, {"CB", 923000000, 915500000},
    {"CC", 907000000, 916500000}, {"CD", 908000000, 918000000},
    {"DA", 905500000, 919000000}, {"DB", 909000000, 920500000},
    {"DC", 911000000, 922000000}, {"DD", 910000000, 923000000},
};
#define CHANNEL_COUNT COUNT_OF(channels)

// 2-FSK, 152.34 kbps, 228 kHz deviation, 812 kHz RX bandwidth,
// sync 0x8585, fixed 6 byte packets, no CRC, no whitening.
// Analog/AGC values follow TI SmartRF Studio's high data rate presets.
static const uint8_t icaptain_preset[] = {
    CC1101_IOCFG0,   0x06, // GD0: asserted on sync, deasserted at end of packet
    CC1101_FIFOTHR,  0x07, // ADC_RETENTION off (required for RX BW > 325 kHz)
    CC1101_SYNC1,    0x85,
    CC1101_SYNC0,    0x85,
    CC1101_PKTLEN,   RX_LEN,
    CC1101_PKTCTRL1, 0x04, // no address check, append RSSI + LQI
    CC1101_PKTCTRL0, 0x00, // fixed length, no CRC, no whitening
    CC1101_FSCTRL1,  0x0E,
    CC1101_FSCTRL0,  0x00,
    CC1101_MDMCFG4,  0x0C, // RX BW 812 kHz, DRATE_E = 12
    CC1101_MDMCFG3,  0x80, // DRATE_M = 128 -> 152,344 bps
    CC1101_MDMCFG2,  0x02, // 2-FSK, 16/16 sync bits
    CC1101_MDMCFG1,  0x22, // 4 preamble bytes on TX
    CC1101_MDMCFG0,  0xF8,
    CC1101_DEVIATN,  0x71, // 228.5 kHz
    CC1101_MCSM1,    0x3C, // stay in RX after a packet
    CC1101_MCSM0,    0x18, // autocal on IDLE -> RX/TX
    CC1101_FOCCFG,   0x1D,
    CC1101_BSCFG,    0x1C,
    CC1101_AGCCTRL2, 0xC7,
    CC1101_AGCCTRL1, 0x00,
    CC1101_AGCCTRL0, 0xB0,
    CC1101_FREND1,   0xB6,
    CC1101_FREND0,   0x10,
    CC1101_FSCAL3,   0xEA,
    CC1101_FSCAL2,   0x2A,
    CC1101_FSCAL1,   0x00,
    CC1101_FSCAL0,   0x1F,
    CC1101_TEST2,    0x88,
    CC1101_TEST1,    0x31,
    CC1101_TEST0,    0x09,
    0,               0,
    // PA table: about 0 dBm at 915 MHz, plenty for a desk
    0x8E,            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

typedef struct {
    uint8_t id[4];
    char answer;
    bool checksum_ok;
    uint8_t raw[5];
    uint8_t repeats;
    uint32_t tick;
} IClickerPacket;

typedef struct {
    FuriMutex* mutex;
    Gui* gui;
    ViewDispatcher* view_dispatcher;
    View* main_view;
    VariableItemList* settings;
    VariableItem* welcome_item;
    VariableItem* channel_item;
    VariableItem* question_item;
    VariableItem* base_item;
    TextInput* text_input;
    char welcome[WELCOME_LEN + 1]; // text the base shows on the remote's LCD
    char welcome_edit[WELCOME_LEN + 1];
    NotificationApp* notifications;

    uint8_t channel;
    IClickerPacket history[HISTORY_LEN];
    uint8_t history_count;
    uint32_t packets; // third sync byte matched
    uint32_t noise; // synced on 85 85 but third byte wasn't 85
    uint8_t last_noise[RX_LEN];
    uint8_t rx_len; // bytes captured after the 2 byte sync
    uint8_t last_long[RX_LEN_LONG];
    char last_entry[40]; // decoded numeric/alpha answer
    bool last_entry_crc_ok;
    uint32_t longs;
    int8_t rssi;

    bool base_mode; // transmit welcome packets and ACKs
    uint8_t question_mode;
    uint32_t acks;
    uint32_t last_welcome;

    // Live tally: each remote counts once, under its latest answer
    struct {
        uint8_t id[4];
        char answer;
    } voters[VOTERS_MAX];
    uint16_t voter_count;
    uint16_t tally[5]; // A-E
} ICaptain;

typedef struct {
    const char* name;
    uint8_t mode1;
    uint8_t mode2;
} IClickerQuestionMode;

// From Ammar Askar's base station firmware reversing
static const IClickerQuestionMode question_modes[] = {
    {"ABC", 0x92, 0x62},
    {"Num", 0x93, 0x63},
    {"Alpha", 0x9B, 0x6B},
};
#define QUESTION_MODE_COUNT COUNT_OF(question_modes)


// ---- CC1101 access -------------------------------------------------------
// The firmware's packet helpers assume a length byte, which iClicker packets
// don't have, so FIFO and status reads go over SPI directly.

static const FuriHalSpiBusHandle* const spi = &furi_hal_spi_bus_handle_subghz;

static void cc_trx(uint8_t* tx, uint8_t* rx, size_t size) {
    furi_hal_spi_acquire(spi);
    FuriHalCortexTimer timer = furi_hal_cortex_timer_get(1000);
    while(furi_hal_gpio_read(spi->miso)) {
        if(furi_hal_cortex_timer_is_expired(timer)) break;
    }
    furi_hal_spi_bus_trx(spi, tx, rx, size, 100);
    furi_hal_spi_release(spi);
}

static uint8_t cc_read_status(uint8_t reg) {
    uint8_t tx[2] = {reg | CC1101_READ | CC1101_BURST, 0};
    uint8_t rx[2] = {0};
    cc_trx(tx, rx, 2);
    return rx[1];
}

static void cc_read_fifo(uint8_t* data, uint8_t size) {
    uint8_t tx[1 + RX_FIFO_MAX] = {CC1101_FIFO | CC1101_READ | CC1101_BURST};
    uint8_t rx[1 + RX_FIFO_MAX] = {0};
    furi_check(size <= RX_FIFO_MAX);
    cc_trx(tx, rx, 1 + size);
    memcpy(data, rx + 1, size);
}

static void cc_write_reg(uint8_t reg, uint8_t value) {
    uint8_t tx[2] = {reg, value};
    uint8_t rx[2] = {0};
    cc_trx(tx, rx, 2);
}

static void cc_strobe(uint8_t strobe) {
    uint8_t tx[1] = {strobe};
    uint8_t rx[1] = {0};
    cc_trx(tx, rx, 1);
}

static void cc_write_fifo(const uint8_t* data, uint8_t size) {
    uint8_t tx[1 + TX_MAX] = {CC1101_FIFO | CC1101_BURST};
    uint8_t rx[1 + TX_MAX] = {0};
    furi_check(size <= TX_MAX);
    memcpy(tx + 1, data, size);
    cc_trx(tx, rx, 1 + size);
}

static void radio_restart_rx(void) {
    furi_hal_subghz_idle();
    furi_hal_subghz_flush_rx();
    furi_hal_subghz_rx();
}

static void radio_tune(ICaptain* app) {
    furi_hal_subghz_idle();
    cc_write_reg(CC1101_PKTLEN, app->rx_len);
    furi_hal_subghz_set_frequency_and_path(channels[app->channel].remote_tx);
    furi_hal_subghz_flush_rx();
    furi_hal_subghz_rx();
}

// Send one packet on the base -> remote frequency, then go back to listening.
// On air: [AA preamble] sync1 sync0 data...
static void radio_tx(ICaptain* app, uint8_t sync1, uint8_t sync0, const uint8_t* data, uint8_t size) {
    uint32_t freq = channels[app->channel].base_tx;
    // No region check here: the firmware's table is not consulted, so picking
    // a channel whose base frequency is legal where you are is up to the user.
    uint32_t t0 = DWT->CYCCNT;

    furi_hal_subghz_idle();
    furi_hal_subghz_set_frequency_and_path(freq);
    cc_write_reg(CC1101_SYNC1, sync1);
    cc_write_reg(CC1101_SYNC0, sync0);
    cc_write_reg(CC1101_PKTLEN, size);
    furi_hal_subghz_flush_tx();
    cc_write_fifo(data, size);
    cc_strobe(CC1101_STROBE_STX);

    // TXOFF_MODE is IDLE, so wait for the radio to fall back to it
    FuriHalCortexTimer timer = furi_hal_cortex_timer_get(20000);
    uint32_t t1 = DWT->CYCCNT;
    uint32_t t_tx = 0;
    uint8_t state;
    bool saw_tx = false;
    while((state = (cc_read_status(CC1101_STATUS_MARCSTATE) & 0x1F)) != 0x01) {
        if(state == 0x13 && !saw_tx) {
            saw_tx = true;
            t_tx = DWT->CYCCNT;
        }
        if(furi_hal_cortex_timer_is_expired(timer)) {
            FURI_LOG_W(TAG, "tx timeout");
            break;
        }
    }
    uint32_t t2 = DWT->CYCCNT;
    uint32_t mhz = SystemCoreClock / 1000000;
    FURI_LOG_D(
        TAG,
        "tx %u bytes on %lu: setup %lu us, to TX %lu us, on air %lu us, saw_tx %d, last state %02X",
        size,
        freq,
        (t1 - t0) / mhz,
        saw_tx ? (t_tx - t1) / mhz : 0,
        saw_tx ? (t2 - t_tx) / mhz : 0,
        saw_tx,
        state);
    furi_hal_subghz_idle();
    furi_hal_subghz_flush_tx();

    cc_write_reg(CC1101_SYNC1, 0x85);
    cc_write_reg(CC1101_SYNC0, 0x85);
    cc_write_reg(CC1101_PKTLEN, app->rx_len);
    furi_hal_subghz_set_frequency_and_path(channels[app->channel].remote_tx);
    furi_hal_subghz_flush_rx();
    furi_hal_subghz_rx();
}

// ---- iClicker protocol (ported from iSkipper) ----------------------------

static void iclicker_decode_id(const uint8_t* e, uint8_t* id) {
    id[0] = (e[0] >> 3) | ((e[2] & 0x1) << 5) | ((e[1] & 0x1) << 6) | ((e[0] & 0x4) << 5);
    id[1] = ((e[0] & 0x1) << 7) | (e[1] >> 1) | (e[2] >> 7);
    id[2] = ((e[2] & 0x7c) << 1) | (e[3] >> 5);
    id[3] = id[0] ^ id[1] ^ id[2];
}

static char iclicker_decode_answer(uint8_t nibble) {
    switch(nibble & 0x0F) {
    case 0x1:
        return 'A';
    case 0x5:
        return 'B';
    case 0xD:
        return 'C';
    case 0xE:
        return 'D';
    case 0xA:
        return 'E';
    case 0x2:
        return 'P';
    default:
        return '?';
    }
}

// CRC-16/CCITT-FALSE: poly 0x1021, init 0xFFFF, MSB first, no final XOR
static uint16_t iclicker_crc16(const uint8_t* data, size_t size) {
    uint16_t crc = 0xFFFF;
    for(size_t i = 0; i < size; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for(uint8_t bit = 0; bit < 8; bit++) crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1;
    }
    return crc;
}

// Numeric answer, 12 bytes after the 85 85 85 sync:
//   E0 E1 E2 (E3 & F0 | 3) 33 | 4 bytes of entry nibbles | point | CRC16 hi lo
// Entry nibbles are left aligned: 1 unused, 2-B digits 0-9, C 'E', D '-', E '^'.
// The high nibble of the point byte is a mask: 8 >> n puts a decimal point
// after the n-th character (seen for n = 1, 2, 3).
// The CRC covers the first 10 bytes.
static bool iclicker_decode_entry(const uint8_t* p, char* out, size_t out_size) {
    static const char symbols[16] = "? 0123456789E-^?";
    size_t n = 0;
    uint8_t point_mask = p[9] >> 4;
    for(uint8_t i = 0; i < 8 && n + 2 < out_size; i++) {
        if(i < 4 && (point_mask & (0x8 >> i)) && i > 0) out[n++] = '.';
        uint8_t nibble = (i & 1) ? (p[5 + i / 2] & 0x0F) : (p[5 + i / 2] >> 4);
        if(nibble == 0x1) continue;
        out[n++] = symbols[nibble];
    }
    out[n] = 0;
    return iclicker_crc16(p, 10) == (((uint16_t)p[10] << 8) | p[11]);
}

// Short answer, 15 bytes after the 85 85 85 sync:
//   E0 E1 E2 (E3 & F0 | B) BB | 8 character bytes | CRC16 hi lo
// Characters are left aligned: 01 unused, 03 'A' ... 1C 'Z'. Codes for
// digits and symbols haven't been sampled. The CRC covers the first 13 bytes.
static bool iclicker_decode_alpha(const uint8_t* p, char* out, size_t out_size) {
    size_t n = 0;
    for(uint8_t i = 0; i < 8 && n + 4 < out_size; i++) {
        uint8_t c = p[5 + i];
        if(c == 0x01) continue;
        if(c >= 0x03 && c <= 0x1C) {
            out[n++] = 'A' + c - 0x03;
        } else {
            n += snprintf(out + n, out_size - n, "<%02X>", c);
        }
    }
    out[n] = 0;
    return iclicker_crc16(p, 13) == (((uint16_t)p[13] << 8) | p[14]);
}

// Characters the remote's LCD can show in the welcome text. 0 means blank.
static uint8_t iclicker_welcome_char(char c) {
    if(c >= '1' && c <= '9') return 0x81 + (c - '1');
    if(c == '0') return 0x8A;
    if(c >= 'a' && c <= 'z') c -= 'a' - 'A';
    if(c >= 'A' && c <= 'Z') return 0x8B + (c - 'A');
    if(c == '-') return 0xA5;
    if(c == '+') return 0xA6;
    if(c == '=') return 0xA7;
    if(c == '?') return 0xA8;
    if(c == '_') return 0xA9;
    return 0x00;
}

// Welcome: 55 55 55 36 36 36 | 8 chars | mode1 | count lo hi | mode2 | sum
static void icaptain_send_welcome(ICaptain* app) {
    const IClickerQuestionMode* mode = &question_modes[app->question_mode];
    uint8_t tx[17] = {0x55, 0x36, 0x36, 0x36};
    uint8_t* body = tx + 4;
    size_t welcome_len = strlen(app->welcome);
    for(uint8_t i = 0; i < WELCOME_LEN; i++)
        body[i] = i < welcome_len ? iclicker_welcome_char(app->welcome[i]) : 0x00;
    body[8] = mode->mode1;
    body[9] = 0xAA;
    body[10] = 0xAA;
    body[11] = mode->mode2;
    uint8_t sum = 0;
    for(uint8_t i = 0; i < 12; i++) sum += body[i];
    body[12] = sum;
    radio_tx(app, 0x55, 0x55, tx, sizeof(tx));
}

// ACK (answer accepted): 55 55 55 | E0 E1 ~E2 (E3 & F0 | n) nn
// n is the low nibble of the welcome packet's mode byte: 2 for multiple
// choice, 3 for numeric, B for short answer. The remote checks it: the
// multiple choice ACK sent to a numeric answer knocks it out of numeric mode.
static void icaptain_send_ack(ICaptain* app, const uint8_t* e) {
    uint8_t n = question_modes[app->question_mode].mode1 & 0x0F;
    uint8_t tx[6] = {0x55, e[0], e[1], (uint8_t)~e[2], (e[3] & 0xF0) | n, (n << 4) | n};
    radio_tx(app, 0x55, 0x55, tx, sizeof(tx));
}

static void icaptain_tally(ICaptain* app, const uint8_t* id, char answer) {
    if(answer < 'A' || answer > 'E') return;
    for(uint16_t i = 0; i < app->voter_count; i++) {
        if(memcmp(app->voters[i].id, id, 4) == 0) {
            app->tally[app->voters[i].answer - 'A']--;
            app->voters[i].answer = answer;
            app->tally[answer - 'A']++;
            return;
        }
    }
    if(app->voter_count == VOTERS_MAX) return;
    memcpy(app->voters[app->voter_count].id, id, 4);
    app->voters[app->voter_count].answer = answer;
    app->voter_count++;
    app->tally[answer - 'A']++;
}

static void icaptain_handle_rx(ICaptain* app, const uint8_t* buf) {
    FURI_LOG_I(
        TAG,
        "rx %02X %02X %02X %02X %02X %02X rssi %d",
        buf[0],
        buf[1],
        buf[2],
        buf[3],
        buf[4],
        buf[5],
        app->rssi);

    if(buf[0] != 0x85) {
        app->noise++;
        memcpy(app->last_noise, buf, RX_LEN);
        return;
    }

    const uint8_t* p = buf + 1;
    IClickerPacket packet;
    memcpy(packet.raw, p, 5);
    iclicker_decode_id(p, packet.id);
    packet.answer = iclicker_decode_answer(p[3]);
    packet.checksum_ok = ((uint8_t)(p[0] + p[1] + p[2] + p[3]) == p[4]);
    packet.repeats = 1;
    packet.tick = furi_get_tick();
    app->packets++;
    if(packet.checksum_ok) icaptain_tally(app, packet.id, packet.answer);

    // The remote sends each press several times; show those as one line
    IClickerPacket* last = &app->history[0];
    if(app->history_count && memcmp(last->raw, packet.raw, 5) == 0 &&
       packet.tick - last->tick < REPEAT_MS) {
        last->repeats++;
        last->tick = packet.tick;
    } else {
        memmove(&app->history[1], &app->history[0], sizeof(IClickerPacket) * (HISTORY_LEN - 1));
        app->history[0] = packet;
        if(app->history_count < HISTORY_LEN) app->history_count++;
    }

    notification_message(
        app->notifications, packet.checksum_ok ? &sequence_blink_green_10 : &sequence_blink_red_10);
}

static bool icaptain_poll_radio(ICaptain* app) {
    bool updated = false;
    uint8_t rxbytes = cc_read_status(CC1101_STATUS_RXBYTES);

    if(rxbytes & 0x80) { // FIFO overflow
        FURI_LOG_W(TAG, "rx overflow");
        radio_restart_rx();
        return false;
    }

    uint8_t available = rxbytes & 0x7F;
    uint8_t ack_for[4];
    bool ack = false;
    bool welcome = false;
    const uint8_t fifo_len = app->rx_len + 2;
    while(available >= fifo_len) {
        uint8_t buf[RX_FIFO_MAX];
        cc_read_fifo(buf, fifo_len);
        available -= fifo_len;

        furi_mutex_acquire(app->mutex, FuriWaitForever);
        if(buf[0] == 0x85) app->rssi = (int8_t)(((int8_t)buf[app->rx_len]) / 2 - 74);
        if(app->rx_len != RX_LEN) {
            bool short_packet = (buf[4] & 0x0F) != 0x3 &&
                                (uint8_t)(buf[1] + buf[2] + buf[3] + buf[4]) == buf[5];
            if(buf[0] == 0x85 && short_packet) {
                // A 5 byte packet (e.g. the Refresh button's ping) seen while
                // capturing long ones
                icaptain_handle_rx(app, buf);
                if(app->base_mode && (buf[4] & 0x0F) == 0x2) welcome = true;
                updated = true;
            } else if(buf[0] == 0x85) {
                char hex[RX_LEN_LONG * 3 + 1];
                for(uint8_t i = 0; i < app->rx_len; i++)
                    snprintf(hex + i * 3, 4, "%02X ", buf[i]);
                FURI_LOG_I(TAG, "long %srssi %d", hex, app->rssi);
                memset(app->last_long, 0, RX_LEN_LONG);
                memcpy(app->last_long, buf, app->rx_len);
                app->longs++;
                if(app->question_mode == 1) {
                    app->last_entry_crc_ok =
                        iclicker_decode_entry(buf + 1, app->last_entry, sizeof(app->last_entry));
                } else {
                    app->last_entry_crc_ok =
                        iclicker_decode_alpha(buf + 1, app->last_entry, sizeof(app->last_entry));
                }
                if(app->base_mode && app->last_entry_crc_ok) {
                    memcpy(ack_for, buf + 1, 4);
                    ack = true;
                    app->acks++;
                }
                updated = true;
            }
            furi_mutex_release(app->mutex);
            continue;
        }
        icaptain_handle_rx(app, buf);
        if(app->base_mode && buf[0] == 0x85 &&
           (uint8_t)(buf[1] + buf[2] + buf[3] + buf[4]) == buf[5]) {
            if((buf[4] & 0x0F) == 0x2) {
                // Ping: the remote wants to know the question type
                welcome = true;
            } else {
                memcpy(ack_for, buf + 1, 4);
                ack = true;
                app->acks++;
            }
        }
        furi_mutex_release(app->mutex);
        updated = true;
    }
    if(ack) icaptain_send_ack(app, ack_for);
    if(welcome) {
        app->last_welcome = furi_get_tick();
        icaptain_send_welcome(app);
    }
    return updated;
}

// ---- UI -------------------------------------------------------------------

typedef struct {
    ICaptain* app;
} ICaptainMainModel;

static void icaptain_draw(Canvas* canvas, void* model) {
    ICaptain* app = ((ICaptainMainModel*)model)->app;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    char line[64];

    canvas_clear(canvas);
    canvas_set_font(canvas, FontPrimary);
    if(app->base_mode) {
        snprintf(line, sizeof(line), "Base %s", question_modes[app->question_mode].name);
        canvas_draw_str(canvas, 0, 9, line);
    } else {
        canvas_draw_str(canvas, 0, 9, "iCaptain");
    }
    canvas_set_font(canvas, FontSecondary);
    const IClickerChannel* ch = &channels[app->channel];
    snprintf(
        line,
        sizeof(line),
        "<%s %lu.%lu>",
        ch->name,
        ch->remote_tx / 1000000,
        (ch->remote_tx / 100000) % 10);
    canvas_draw_str_aligned(canvas, 127, 1, AlignRight, AlignTop, line);
    canvas_draw_line(canvas, 0, 11, 127, 11);

    if(app->rx_len != RX_LEN) {
        if(app->longs) {
            canvas_set_font(canvas, FontPrimary);
            snprintf(
                line,
                sizeof(line),
                "Entry: %s%s",
                app->last_entry,
                app->last_entry_crc_ok ? "" : " (bad crc)");
            canvas_draw_str(canvas, 0, 22, line);
            canvas_set_font(canvas, FontSecondary);
            const uint8_t* n = app->last_long;
            for(uint8_t row = 0; row < 2; row++) {
                snprintf(
                    line,
                    sizeof(line),
                    "%02X %02X %02X %02X %02X %02X %02X %02X",
                    n[0],
                    n[1],
                    n[2],
                    n[3],
                    n[4],
                    n[5],
                    n[6],
                    n[7]);
                canvas_draw_str(canvas, 0, 33 + row * 10, line);
                n += 8;
            }
        } else {
            canvas_draw_str(canvas, 0, 22, "Waiting for an entry...");
        }
    } else if(app->history_count == 0) {
        canvas_draw_str(canvas, 0, 24, "Listening for a remote...");
        if(app->noise) {
            const uint8_t* n = app->last_noise;
            snprintf(
                line,
                sizeof(line),
                "?? %02X %02X %02X %02X %02X %02X",
                n[0],
                n[1],
                n[2],
                n[3],
                n[4],
                n[5]);
            canvas_draw_str(canvas, 0, 36, line);
        }
    } else {
        for(uint8_t i = 0; i < app->history_count; i++) {
            const IClickerPacket* p = &app->history[i];
            snprintf(
                line,
                sizeof(line),
                "%02X%02X%02X%02X  %c  x%u%s",
                p->id[0],
                p->id[1],
                p->id[2],
                p->id[3],
                p->answer,
                p->repeats,
                p->checksum_ok ? "" : " bad sum");
            if(i == 0) canvas_set_font(canvas, FontPrimary);
            canvas_draw_str(canvas, 0, 22 + i * 10, line);
            canvas_set_font(canvas, FontSecondary);
        }
    }

    // Tally row: one cell per answer, the current leader(s) inverted
    if(app->rx_len == RX_LEN && app->voter_count) {
        uint16_t top = 0;
        for(uint8_t i = 0; i < 5; i++) top = MAX(top, app->tally[i]);
        for(uint8_t i = 0; i < 5; i++) {
            const uint8_t x = i * 26;
            snprintf(line, sizeof(line), "%c %u", 'A' + i, app->tally[i]);
            if(app->tally[i] == top) {
                canvas_draw_box(canvas, x, 45, 24, 10);
                canvas_set_color(canvas, ColorWhite);
            } else {
                canvas_draw_frame(canvas, x, 45, 24, 10);
            }
            canvas_draw_str_aligned(canvas, x + 12, 46, AlignCenter, AlignTop, line);
            canvas_set_color(canvas, ColorBlack);
        }
    }

    if(app->rx_len != RX_LEN) {
        snprintf(
            line, sizeof(line), "rx %lu  acks %lu  %ddBm", app->longs, app->acks, app->rssi);
    } else if(app->base_mode) {
        snprintf(
            line, sizeof(line), "pkts %lu  acks %lu  %ddBm", app->packets, app->acks, app->rssi);
    } else {
        snprintf(
            line, sizeof(line), "pkts %lu  noise %lu  %ddBm", app->packets, app->noise, app->rssi);
    }
    canvas_draw_str(canvas, 0, 63, line);

    furi_mutex_release(app->mutex);
}

static void icaptain_redraw(ICaptain* app) {
    with_view_model(app->main_view, ICaptainMainModel * model, { UNUSED(model); }, true);
}

// ---- Settings -------------------------------------------------------------

static void icaptain_settings_load(ICaptain* app) {
    strlcpy(app->welcome, WELCOME_DEFAULT, sizeof(app->welcome));

    Storage* storage = furi_record_open(RECORD_STORAGE);
    FlipperFormat* file = flipper_format_file_alloc(storage);
    FuriString* text = furi_string_alloc();
    do {
        if(!flipper_format_file_open_existing(file, SETTINGS_PATH)) break;
        uint32_t version = 0;
        if(!flipper_format_read_header(file, text, &version)) break;
        if(furi_string_cmp_str(text, SETTINGS_HEADER) != 0 || version != SETTINGS_VERSION) break;

        if(flipper_format_read_string(file, "Welcome", text)) {
            strlcpy(app->welcome, furi_string_get_cstr(text), sizeof(app->welcome));
        }
        uint32_t value = 0;
        if(flipper_format_read_uint32(file, "Channel", &value, 1) && value < CHANNEL_COUNT) {
            app->channel = value;
        }
        if(flipper_format_read_uint32(file, "Question", &value, 1) &&
           value < QUESTION_MODE_COUNT) {
            app->question_mode = value;
        }
    } while(false);
    furi_string_free(text);
    flipper_format_free(file);
    furi_record_close(RECORD_STORAGE);
}

static void icaptain_settings_save(ICaptain* app) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    FlipperFormat* file = flipper_format_file_alloc(storage);
    bool ok = false;
    do {
        if(!flipper_format_file_open_always(file, SETTINGS_PATH)) break;
        if(!flipper_format_write_header_cstr(file, SETTINGS_HEADER, SETTINGS_VERSION)) break;
        if(!flipper_format_write_string_cstr(file, "Welcome", app->welcome)) break;
        uint32_t value = app->channel;
        if(!flipper_format_write_uint32(file, "Channel", &value, 1)) break;
        value = app->question_mode;
        if(!flipper_format_write_uint32(file, "Question", &value, 1)) break;
        ok = true;
    } while(false);
    if(!ok) FURI_LOG_E(TAG, "could not save %s", SETTINGS_PATH);
    flipper_format_free(file);
    furi_record_close(RECORD_STORAGE);
}

static uint8_t icaptain_rx_len_for_mode(uint8_t question_mode) {
    return question_mode == 0 ? RX_LEN : question_mode == 1 ? RX_LEN_NUM : RX_LEN_LONG;
}

static void icaptain_set_channel(ICaptain* app, uint8_t channel) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->channel = channel % CHANNEL_COUNT;
    furi_mutex_release(app->mutex);
    radio_tune(app);
}

static void icaptain_set_question_mode(ICaptain* app, uint8_t question_mode) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->question_mode = question_mode % QUESTION_MODE_COUNT;
    app->rx_len = icaptain_rx_len_for_mode(app->question_mode);
    furi_mutex_release(app->mutex);
    radio_tune(app);
    FURI_LOG_I(TAG, "question mode %s", question_modes[app->question_mode].name);
}

static void icaptain_settings_refresh(ICaptain* app) {
    variable_item_set_current_value_text(app->welcome_item, app->welcome);
    variable_item_set_current_value_index(app->channel_item, app->channel);
    variable_item_set_current_value_text(app->channel_item, channels[app->channel].name);
    variable_item_set_current_value_index(app->question_item, app->question_mode);
    variable_item_set_current_value_text(
        app->question_item, question_modes[app->question_mode].name);
    variable_item_set_current_value_index(app->base_item, app->base_mode ? 1 : 0);
    variable_item_set_current_value_text(app->base_item, app->base_mode ? "On" : "Off");
}

static void icaptain_channel_changed(VariableItem* item) {
    ICaptain* app = variable_item_get_context(item);
    icaptain_set_channel(app, variable_item_get_current_value_index(item));
    variable_item_set_current_value_text(item, channels[app->channel].name);
    icaptain_settings_save(app);
}

static void icaptain_question_changed(VariableItem* item) {
    ICaptain* app = variable_item_get_context(item);
    icaptain_set_question_mode(app, variable_item_get_current_value_index(item));
    variable_item_set_current_value_text(item, question_modes[app->question_mode].name);
    icaptain_settings_save(app);
}

static void icaptain_base_changed(VariableItem* item) {
    ICaptain* app = variable_item_get_context(item);
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->base_mode = variable_item_get_current_value_index(item) == 1;
    furi_mutex_release(app->mutex);
    variable_item_set_current_value_text(item, app->base_mode ? "On" : "Off");
}

static bool icaptain_welcome_validator(const char* text, FuriString* error, void* ctx) {
    UNUSED(ctx);
    for(const char* c = text; *c; c++) {
        if(*c != ' ' && iclicker_welcome_char(*c) == 0x00) {
            furi_string_printf(error, "Can't show '%c'.\nUse A-Z 0-9\n- + = ? _ space", *c);
            return false;
        }
    }
    return true;
}

static void icaptain_welcome_entered(void* ctx) {
    ICaptain* app = ctx;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    for(size_t i = 0; i <= WELCOME_LEN; i++) {
        char c = app->welcome_edit[i];
        app->welcome[i] = (c >= 'a' && c <= 'z') ? c - ('a' - 'A') : c;
    }
    app->welcome[WELCOME_LEN] = 0;
    furi_mutex_release(app->mutex);
    icaptain_settings_save(app);
    icaptain_settings_refresh(app);
    view_dispatcher_switch_to_view(app->view_dispatcher, ICaptainViewSettings);
}

static void icaptain_settings_enter(void* ctx, uint32_t index) {
    ICaptain* app = ctx;
    if(index != 0) return; // only the welcome text opens an editor
    strlcpy(app->welcome_edit, app->welcome, sizeof(app->welcome_edit));
    text_input_set_header_text(app->text_input, "Welcome text (8 max)");
    text_input_set_validator(app->text_input, icaptain_welcome_validator, app);
    text_input_set_result_callback(
        app->text_input,
        icaptain_welcome_entered,
        app,
        app->welcome_edit,
        sizeof(app->welcome_edit),
        false);
    view_dispatcher_switch_to_view(app->view_dispatcher, ICaptainViewTextInput);
}

// ---- Main view input and app lifecycle -------------------------------------

static bool icaptain_input(InputEvent* event, void* ctx) {
    ICaptain* app = ctx;
    if(event->type == InputTypeLong && event->key == InputKeyOk) {
        icaptain_settings_refresh(app);
        view_dispatcher_switch_to_view(app->view_dispatcher, ICaptainViewSettings);
        return true;
    }
    if(event->type != InputTypeShort && event->type != InputTypeRepeat) return false;

    switch(event->key) {
    case InputKeyRight:
        icaptain_set_channel(app, app->channel + 1);
        icaptain_settings_save(app);
        break;
    case InputKeyLeft:
        icaptain_set_channel(app, app->channel + CHANNEL_COUNT - 1);
        icaptain_settings_save(app);
        break;
    case InputKeyUp:
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        app->base_mode = !app->base_mode;
        furi_mutex_release(app->mutex);
        FURI_LOG_I(TAG, "base mode %d", app->base_mode);
        break;
    case InputKeyDown:
        icaptain_set_question_mode(app, app->question_mode + 1);
        icaptain_settings_save(app);
        break;
    case InputKeyOk:
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        app->history_count = 0;
        app->packets = 0;
        app->noise = 0;
        app->acks = 0;
        app->longs = 0;
        app->voter_count = 0;
        memset(app->tally, 0, sizeof(app->tally));
        furi_mutex_release(app->mutex);
        break;
    default:
        return false; // Back falls through to the navigation callback
    }
    icaptain_redraw(app);
    return true;
}

// Runs every POLL_MS on the app thread, whichever view is showing, so the
// base keeps answering while the settings are open.
static void icaptain_tick(void* ctx) {
    ICaptain* app = ctx;
    if(app->base_mode && furi_get_tick() - app->last_welcome > WELCOME_MS) {
        app->last_welcome = furi_get_tick();
        icaptain_send_welcome(app);
    }
    if(icaptain_poll_radio(app)) icaptain_redraw(app);
}

static uint32_t icaptain_exit(void* ctx) {
    UNUSED(ctx);
    return VIEW_NONE;
}

static uint32_t icaptain_back_to_main(void* ctx) {
    UNUSED(ctx);
    return ICaptainViewMain;
}

static uint32_t icaptain_back_to_settings(void* ctx) {
    UNUSED(ctx);
    return ICaptainViewSettings;
}

int32_t icaptain_app(void* p) {
    UNUSED(p);
    ICaptain* app = malloc(sizeof(ICaptain));
    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->notifications = furi_record_open(RECORD_NOTIFICATION);
    app->gui = furi_record_open(RECORD_GUI);
    icaptain_settings_load(app);
    app->rx_len = icaptain_rx_len_for_mode(app->question_mode);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_tick_event_callback(app->view_dispatcher, icaptain_tick, POLL_MS);

    app->main_view = view_alloc();
    view_allocate_model(app->main_view, ViewModelTypeLockFree, sizeof(ICaptainMainModel));
    with_view_model(app->main_view, ICaptainMainModel * model, { model->app = app; }, false);
    view_set_context(app->main_view, app);
    view_set_draw_callback(app->main_view, icaptain_draw);
    view_set_input_callback(app->main_view, icaptain_input);
    view_set_previous_callback(app->main_view, icaptain_exit);
    view_dispatcher_add_view(app->view_dispatcher, ICaptainViewMain, app->main_view);

    app->settings = variable_item_list_alloc();
    app->welcome_item = variable_item_list_add(app->settings, "Welcome", 1, NULL, app);
    app->channel_item = variable_item_list_add(
        app->settings, "Channel", CHANNEL_COUNT, icaptain_channel_changed, app);
    app->question_item = variable_item_list_add(
        app->settings, "Question", QUESTION_MODE_COUNT, icaptain_question_changed, app);
    app->base_item = variable_item_list_add(app->settings, "Base mode", 2, icaptain_base_changed, app);
    variable_item_list_set_enter_callback(app->settings, icaptain_settings_enter, app);
    view_set_previous_callback(variable_item_list_get_view(app->settings), icaptain_back_to_main);
    view_dispatcher_add_view(
        app->view_dispatcher, ICaptainViewSettings, variable_item_list_get_view(app->settings));

    app->text_input = text_input_alloc();
    view_set_previous_callback(text_input_get_view(app->text_input), icaptain_back_to_settings);
    view_dispatcher_add_view(
        app->view_dispatcher, ICaptainViewTextInput, text_input_get_view(app->text_input));

    furi_hal_power_suppress_charge_enter();
    furi_hal_subghz_reset();
    furi_hal_subghz_load_custom_preset(icaptain_preset);
    radio_tune(app);
    FURI_LOG_I(TAG, "listening on %s", channels[app->channel].name);

    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);
    view_dispatcher_switch_to_view(app->view_dispatcher, ICaptainViewMain);
    view_dispatcher_run(app->view_dispatcher);

    furi_hal_subghz_idle();
    furi_hal_subghz_sleep();
    furi_hal_power_suppress_charge_exit();

    view_dispatcher_remove_view(app->view_dispatcher, ICaptainViewMain);
    view_dispatcher_remove_view(app->view_dispatcher, ICaptainViewSettings);
    view_dispatcher_remove_view(app->view_dispatcher, ICaptainViewTextInput);
    view_free(app->main_view);
    variable_item_list_free(app->settings);
    text_input_free(app->text_input);
    view_dispatcher_free(app->view_dispatcher);
    furi_record_close(RECORD_GUI);
    furi_record_close(RECORD_NOTIFICATION);
    furi_mutex_free(app->mutex);
    free(app);
    return 0;
}
