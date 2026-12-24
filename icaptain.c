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
#include <gui/elements.h>
#include <gui/modules/dialog_ex.h>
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
    ICaptainViewConfirm,
} ICaptainView;

#define RX_LEN      6 // third sync byte + 5 byte packet
#define RX_LEN_NUM  16 // numeric answers are 12 bytes; capture a few extra
#define RX_LEN_LONG 19 // short answers are 15 bytes; capture a few extra
#define RX_FIFO_MAX (RX_LEN_LONG + 2) // CC1101 appends RSSI and LQI
#define TX_MAX      20
#define WELCOME_MS  1000
#define SAVE_DELAY_MS 1500 // settings are written this long after the last change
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
    FuriMutex* mutex;
    Gui* gui;
    NotificationApp* notifications;
    ViewDispatcher* view_dispatcher;
    View* main_view;
    VariableItemList* settings;
    VariableItem* channel_item;
    VariableItem* question_item;
    VariableItem* welcome_item;
    VariableItem* base_tx_item;
    TextInput* text_input;
    DialogEx* confirm;
    char welcome[WELCOME_LEN + 1]; // text the base shows on the remote's LCD
    char welcome_edit[WELCOME_LEN + 1];
    char confirm_text[64];
    char base_tx_text[16];
    bool settings_dirty;
    uint32_t settings_changed_at;

    uint8_t channel;
    uint8_t question_mode;
    uint8_t rx_len; // bytes captured after the 2 byte sync
    bool base_mode; // transmit welcome packets and ACKs
    uint32_t last_welcome;

    // Multiple choice: the latest answer, and a tally where each remote
    // counts once under its latest answer
    bool has_last;
    uint8_t last_id[4];
    char last_answer;
    struct {
        uint8_t id[4];
        char answer;
    } voters[VOTERS_MAX];
    uint16_t voter_count;
    bool voters_full;
    uint16_t tally[5]; // A-E

    // Numeric and text: the latest entry
    uint32_t entries;
    uint8_t entry_id[4];
    char entry[40];
} ICaptain;

typedef struct {
    const char* name; // short, for the header
    const char* long_name; // for the settings list
    uint8_t mode1;
    uint8_t mode2;
} IClickerQuestionMode;

// Mode bytes from Ammar Askar's base station firmware reversing
static const IClickerQuestionMode question_modes[] = {
    {"A-E", "A-E", 0x92, 0x62},
    {"Num", "Numeric", 0x93, 0x63},
    {"Text", "Text", 0x9B, 0x6B},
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
    for(uint8_t i = 0; i < 8 && n + 1 < out_size; i++) {
        uint8_t c = p[5 + i];
        if(c == 0x01) continue;
        if(c >= 0x03 && c <= 0x1C) {
            out[n++] = 'A' + c - 0x03;
        } else {
            out[n++] = '?'; // a code we haven't mapped yet; the raw bytes are in the log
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

// ACKs, as base firmware v6.02 builds them. They tell the remote the current
// question type, whatever it sent:
//   multiple choice:  55 55 55 | E0 E1 E2 E3          (the answer packet echoed)
//   numeric, text:    55 55 55 | E0 E1 ~E2 (E3 & F0 | n) nn   with n = 3 or B
// n is the low nibble of the welcome packet's mode byte. The n form with n = 2
// is what a real base sends when a non multiple choice packet turns up during
// a multiple choice question; the remote accepts it for A-E answers too, and
// sending it to a numeric answer knocks the remote out of numeric mode.
// A first ID byte of 0x55 or 0x00 would look like preamble or silence, so
// the base substitutes 0x99 or 0x66 for it (generate_ack_payload, 0x10BE in
// the firmware): in place in the n form, and as a second copy of the packet
// appended to the echo.
static void icaptain_send_ack(ICaptain* app, const uint8_t* e) {
    const uint8_t e0 = e[0] == 0x55 ? 0x99 : e[0] == 0x00 ? 0x66 : e[0];
    if(app->question_mode == 0) {
        uint8_t tx[9] = {0x55, e[0], e[1], e[2], e[3], e0, e[1], e[2], e[3]};
        radio_tx(app, 0x55, 0x55, tx, e0 == e[0] ? 5 : 9);
        return;
    }
    uint8_t n = question_modes[app->question_mode].mode1 & 0x0F;
    uint8_t tx[6] = {0x55, e0, e[1], (uint8_t)~e[2], (e[3] & 0xF0) | n, (n << 4) | n};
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
    if(app->voter_count == VOTERS_MAX) {
        app->voters_full = true;
        return;
    }
    memcpy(app->voters[app->voter_count].id, id, 4);
    app->voters[app->voter_count].answer = answer;
    app->voter_count++;
    app->tally[answer - 'A']++;
}

// Forget everything heard so far. Caller holds the mutex.
static void icaptain_clear(ICaptain* app) {
    app->has_last = false;
    app->voter_count = 0;
    app->voters_full = false;
    memset(app->tally, 0, sizeof(app->tally));
    app->entries = 0;
    app->entry[0] = 0;
}

// A 5 byte packet: buf is the third sync byte followed by the packet.
// Returns true if it was a valid packet from a remote. Caller holds the mutex.
static bool icaptain_handle_short(ICaptain* app, const uint8_t* buf, int8_t rssi) {
    const uint8_t* p = buf + 1;
    if(buf[0] != 0x85 || (uint8_t)(p[0] + p[1] + p[2] + p[3]) != p[4]) {
        // Noise that happened to match the 2 byte sync, or a damaged packet
        FURI_LOG_D(
            TAG, "junk %02X %02X %02X %02X %02X %02X", buf[0], p[0], p[1], p[2], p[3], p[4]);
        return false;
    }
    FURI_LOG_I(
        TAG, "rx 85 %02X %02X %02X %02X %02X rssi %d", p[0], p[1], p[2], p[3], p[4], rssi);

    char answer = iclicker_decode_answer(p[3]);
    if(answer >= 'A' && answer <= 'E') {
        iclicker_decode_id(p, app->last_id);
        app->last_answer = answer;
        app->has_last = true;
        icaptain_tally(app, app->last_id, answer);
        notification_message(app->notifications, &sequence_blink_green_10);
    }
    return true;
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
        const int8_t rssi = (int8_t)(((int8_t)buf[app->rx_len]) / 2 - 74);
        const uint8_t* p = buf + 1;
        const bool is_ping = (p[3] & 0x0F) == 0x2;

        furi_mutex_acquire(app->mutex, FuriWaitForever);
        // In the numeric and text modes we capture long packets, but 5 byte
        // ones (the Refresh button's ping) still show up at the front of one.
        const bool long_packet = app->rx_len != RX_LEN && buf[0] == 0x85 &&
                                 ((p[3] & 0x0F) == 0x3 || (p[3] & 0x0F) == 0xB);
        if(long_packet) {
            char hex[RX_LEN_LONG * 3 + 1];
            for(uint8_t i = 0; i < app->rx_len; i++) snprintf(hex + i * 3, 4, "%02X ", buf[i]);
            FURI_LOG_I(TAG, "long %srssi %d", hex, rssi);

            char entry[sizeof(app->entry)];
            bool ok = app->question_mode == 1 ? iclicker_decode_entry(p, entry, sizeof(entry)) :
                                                iclicker_decode_alpha(p, entry, sizeof(entry));
            if(ok) {
                strlcpy(app->entry, entry, sizeof(app->entry));
                iclicker_decode_id(p, app->entry_id);
                app->entries++;
                notification_message(app->notifications, &sequence_blink_green_10);
                memcpy(ack_for, p, 4);
                ack = true;
                updated = true;
            }
        } else if(icaptain_handle_short(app, buf, rssi)) {
            if(is_ping) {
                welcome = true; // the remote wants to know the question type
            } else if(app->rx_len == RX_LEN) {
                memcpy(ack_for, p, 4);
                ack = true;
            }
            updated = true;
        }
        furi_mutex_release(app->mutex);
    }

    if(app->base_mode) {
        if(ack) icaptain_send_ack(app, ack_for);
        if(welcome) {
            app->last_welcome = furi_get_tick();
            icaptain_send_welcome(app);
        }
    }
    return updated;
}

// ---- Main screen ------------------------------------------------------------
//
//  0-11   header: state on the left, answer type and channel on the right.
//         Inverted while the base is transmitting.
//  12-51  latest answer, then the tally (A-E) or the latest entry
//  52-63  button bar

typedef struct {
    ICaptain* app;
} ICaptainMainModel;

static void icaptain_format_mhz(char* out, size_t size, uint32_t hz) {
    snprintf(out, size, "%lu.%lu", hz / 1000000, (hz / 100000) % 10);
}

static void icaptain_draw_header(Canvas* canvas, ICaptain* app) {
    const IClickerChannel* ch = &channels[app->channel];
    char line[32];

    // The frequency is shown where it informs a choice (the confirm dialog
    // and Config); here the channel letters are what the user matches.
    if(app->base_mode) {
        canvas_draw_box(canvas, 0, 0, 128, 11);
        canvas_set_color(canvas, ColorWhite);
    }
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 1, 9, app->base_mode ? "Base on" : "Listening");

    canvas_set_font(canvas, FontSecondary);
    snprintf(line, sizeof(line), "%s  %s", question_modes[app->question_mode].name, ch->name);
    canvas_draw_str_aligned(canvas, 126, 2, AlignRight, AlignTop, line);
    canvas_set_color(canvas, ColorBlack);
    if(!app->base_mode) canvas_draw_line(canvas, 0, 11, 127, 11);
}

static void icaptain_draw_idle(Canvas* canvas, ICaptain* app, const char* nothing) {
    char line[40];
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 64, 24, AlignCenter, AlignCenter, nothing);
    snprintf(line, sizeof(line), "Set the remote to channel %s", channels[app->channel].name);
    canvas_draw_str_aligned(canvas, 64, 38, AlignCenter, AlignCenter, line);
}

static void icaptain_draw_tally(Canvas* canvas, ICaptain* app) {
    char line[40];
    if(!app->voter_count) {
        icaptain_draw_idle(canvas, app, "No remotes heard yet");
        return;
    }

    canvas_set_font(canvas, FontSecondary);
    if(app->has_last) {
        snprintf(
            line,
            sizeof(line),
            "%02X%02X%02X%02X  %c",
            app->last_id[0],
            app->last_id[1],
            app->last_id[2],
            app->last_id[3],
            app->last_answer);
        canvas_draw_str(canvas, 0, 21, line);
    }
    snprintf(
        line,
        sizeof(line),
        "%u%s remote%s",
        app->voter_count,
        app->voters_full ? "+" : "",
        app->voter_count == 1 ? "" : "s");
    canvas_draw_str_aligned(canvas, 127, 21, AlignRight, AlignBottom, line);

    // One column per answer, the leader (or tied leaders) inverted
    uint16_t top = 0;
    for(uint8_t i = 0; i < 5; i++) top = MAX(top, app->tally[i]);
    for(uint8_t i = 0; i < 5; i++) {
        const uint8_t x = i * 26;
        // No frame on the others: two big digits fill the whole cell width
        if(app->tally[i] == top) {
            canvas_draw_rbox(canvas, x, 23, 24, 27, 2);
            canvas_set_color(canvas, ColorWhite);
        }
        const char letter[2] = {'A' + i, 0};
        canvas_set_font(canvas, FontSecondary);
        canvas_draw_str_aligned(canvas, x + 12, 25, AlignCenter, AlignTop, letter);
        snprintf(line, sizeof(line), "%u", app->tally[i]);
        // FontBigNumbers fits two digits in a cell
        canvas_set_font(canvas, app->tally[i] < 100 ? FontBigNumbers : FontPrimary);
        canvas_draw_str_aligned(canvas, x + 12, 47, AlignCenter, AlignBottom, line);
        canvas_set_color(canvas, ColorBlack);
    }
}

static void icaptain_draw_entry(Canvas* canvas, ICaptain* app) {
    char line[40];
    if(!app->entries) {
        icaptain_draw_idle(canvas, app, "No entries yet");
        return;
    }

    canvas_set_font(canvas, FontSecondary);
    snprintf(
        line,
        sizeof(line),
        "%02X%02X%02X%02X",
        app->entry_id[0],
        app->entry_id[1],
        app->entry_id[2],
        app->entry_id[3]);
    canvas_draw_str(canvas, 0, 21, line);
    snprintf(line, sizeof(line), "%lu entr%s", app->entries, app->entries == 1 ? "y" : "ies");
    canvas_draw_str_aligned(canvas, 127, 21, AlignRight, AlignBottom, line);

    // FontBigNumbers only has digits, point and minus
    bool big = strlen(app->entry) <= 9;
    for(const char* c = app->entry; *c && big; c++) {
        big = (*c >= '0' && *c <= '9') || *c == '.' || *c == '-';
    }
    canvas_set_font(canvas, big ? FontBigNumbers : FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 37, AlignCenter, AlignCenter, app->entry);
}

static void icaptain_draw(Canvas* canvas, void* model) {
    ICaptain* app = ((ICaptainMainModel*)model)->app;
    furi_mutex_acquire(app->mutex, FuriWaitForever);

    canvas_clear(canvas);
    icaptain_draw_header(canvas, app);
    if(app->rx_len == RX_LEN) {
        icaptain_draw_tally(canvas, app);
    } else {
        icaptain_draw_entry(canvas, app);
    }
    canvas_set_font(canvas, FontSecondary);
    elements_button_left(canvas, "Config");
    elements_button_center(canvas, app->base_mode ? "Stop" : "Base");
    elements_button_right(canvas, "Type");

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
    app->settings_dirty = false;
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

// Writing to the SD card stalls the radio polling, so changes are saved once
// the keys have been quiet for a moment, not on every press.
static void icaptain_settings_touch(ICaptain* app) {
    app->settings_dirty = true;
    app->settings_changed_at = furi_get_tick();
}

static uint8_t icaptain_rx_len_for_mode(uint8_t question_mode) {
    return question_mode == 0 ? RX_LEN : question_mode == 1 ? RX_LEN_NUM : RX_LEN_LONG;
}

static void icaptain_set_base(ICaptain* app, bool on) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->base_mode = on;
    app->last_welcome = 0;
    furi_mutex_release(app->mutex);
    notification_message(
        app->notifications, on ? &sequence_blink_start_magenta : &sequence_blink_stop);
    FURI_LOG_I(TAG, "base mode %d", on);
}

// Changing channel changes the transmit frequency, so the base stops and has
// to be started again on purpose.
static void icaptain_set_channel(ICaptain* app, uint8_t channel) {
    if(app->base_mode) icaptain_set_base(app, false);
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->channel = channel % CHANNEL_COUNT;
    furi_mutex_release(app->mutex);
    radio_tune(app);
    icaptain_settings_touch(app);
}

static void icaptain_set_question_mode(ICaptain* app, uint8_t question_mode) {
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    app->question_mode = question_mode % QUESTION_MODE_COUNT;
    app->rx_len = icaptain_rx_len_for_mode(app->question_mode);
    icaptain_clear(app); // a new question type is a new question
    furi_mutex_release(app->mutex);
    radio_tune(app);
    icaptain_settings_touch(app);
    FURI_LOG_I(TAG, "question mode %s", question_modes[app->question_mode].name);
}

static void icaptain_settings_refresh(ICaptain* app) {
    variable_item_set_current_value_index(app->channel_item, app->channel);
    variable_item_set_current_value_text(app->channel_item, channels[app->channel].name);
    variable_item_set_current_value_index(app->question_item, app->question_mode);
    variable_item_set_current_value_text(
        app->question_item, question_modes[app->question_mode].long_name);
    variable_item_set_current_value_text(app->welcome_item, app->welcome);

    char mhz[12];
    icaptain_format_mhz(mhz, sizeof(mhz), channels[app->channel].base_tx);
    snprintf(app->base_tx_text, sizeof(app->base_tx_text), "%s MHz", mhz);
    variable_item_set_current_value_text(app->base_tx_item, app->base_tx_text);
}

static void icaptain_channel_changed(VariableItem* item) {
    ICaptain* app = variable_item_get_context(item);
    icaptain_set_channel(app, variable_item_get_current_value_index(item));
    icaptain_settings_refresh(app);
}

static void icaptain_question_changed(VariableItem* item) {
    ICaptain* app = variable_item_get_context(item);
    icaptain_set_question_mode(app, variable_item_get_current_value_index(item));
    icaptain_settings_refresh(app);
}

static bool icaptain_welcome_validator(const char* text, FuriString* error, void* ctx) {
    UNUSED(ctx);
    for(const char* c = text; *c; c++) {
        if(*c != ' ' && iclicker_welcome_char(*c) == 0x00) {
            furi_string_printf(error, "The remote can't\nshow '%c'.\nUse A-Z 0-9 _", *c);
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
    if(index != 2) return; // only the welcome text opens an editor
    strlcpy(app->welcome_edit, app->welcome, sizeof(app->welcome_edit));
    text_input_set_header_text(app->text_input, "Welcome text (8 max)");
    text_input_set_validator(app->text_input, icaptain_welcome_validator, app);
    text_input_set_minimum_length(app->text_input, 0);
    text_input_set_result_callback(
        app->text_input,
        icaptain_welcome_entered,
        app,
        app->welcome_edit,
        sizeof(app->welcome_edit),
        false);
    view_dispatcher_switch_to_view(app->view_dispatcher, ICaptainViewTextInput);
}

// ---- Starting the base ------------------------------------------------------

static void icaptain_confirm_result(DialogExResult result, void* ctx) {
    ICaptain* app = ctx;
    if(result == DialogExResultRight) icaptain_set_base(app, true);
    view_dispatcher_switch_to_view(app->view_dispatcher, ICaptainViewMain);
}

// Transmitting is never a single key press: say what will go out and where.
static void icaptain_confirm_show(ICaptain* app) {
    char mhz[12];
    icaptain_format_mhz(mhz, sizeof(mhz), channels[app->channel].base_tx);
    snprintf(
        app->confirm_text,
        sizeof(app->confirm_text),
        "Transmits on %s MHz\n(channel %s) once a second",
        mhz,
        channels[app->channel].name);
    dialog_ex_set_header(app->confirm, "Start base station?", 64, 2, AlignCenter, AlignTop);
    dialog_ex_set_text(app->confirm, app->confirm_text, 64, 30, AlignCenter, AlignCenter);
    dialog_ex_set_left_button_text(app->confirm, "Cancel");
    dialog_ex_set_right_button_text(app->confirm, "Start");
    view_dispatcher_switch_to_view(app->view_dispatcher, ICaptainViewConfirm);
}

// ---- Main view input and app lifecycle -------------------------------------

static bool icaptain_input(InputEvent* event, void* ctx) {
    ICaptain* app = ctx;
    const bool is_short = event->type == InputTypeShort;
    const bool is_repeat = event->type == InputTypeRepeat;

    if(event->key == InputKeyUp && (is_short || is_repeat)) {
        icaptain_set_channel(app, app->channel + 1);
    } else if(event->key == InputKeyDown && (is_short || is_repeat)) {
        icaptain_set_channel(app, app->channel + CHANNEL_COUNT - 1);
    } else if(event->key == InputKeyLeft && is_short) {
        icaptain_settings_refresh(app);
        view_dispatcher_switch_to_view(app->view_dispatcher, ICaptainViewSettings);
    } else if(event->key == InputKeyRight && is_short) {
        icaptain_set_question_mode(app, app->question_mode + 1);
    } else if(event->key == InputKeyOk && is_short) {
        if(app->base_mode) {
            icaptain_set_base(app, false);
        } else {
            icaptain_confirm_show(app);
        }
    } else if(event->key == InputKeyOk && event->type == InputTypeLong) {
        furi_mutex_acquire(app->mutex, FuriWaitForever);
        icaptain_clear(app);
        furi_mutex_release(app->mutex);
        notification_message(app->notifications, &sequence_single_vibro);
    } else {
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
    if(app->settings_dirty && furi_get_tick() - app->settings_changed_at > SAVE_DELAY_MS) {
        icaptain_settings_save(app);
    }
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
    app->channel_item = variable_item_list_add(
        app->settings, "Channel", CHANNEL_COUNT, icaptain_channel_changed, app);
    app->question_item = variable_item_list_add(
        app->settings, "Answer type", QUESTION_MODE_COUNT, icaptain_question_changed, app);
    app->welcome_item = variable_item_list_add(app->settings, "Welcome", 1, NULL, app);
    app->base_tx_item = variable_item_list_add(app->settings, "Base TX", 1, NULL, app);
    variable_item_list_set_enter_callback(app->settings, icaptain_settings_enter, app);
    view_set_previous_callback(variable_item_list_get_view(app->settings), icaptain_back_to_main);
    view_dispatcher_add_view(
        app->view_dispatcher, ICaptainViewSettings, variable_item_list_get_view(app->settings));

    app->text_input = text_input_alloc();
    view_set_previous_callback(text_input_get_view(app->text_input), icaptain_back_to_settings);
    view_dispatcher_add_view(
        app->view_dispatcher, ICaptainViewTextInput, text_input_get_view(app->text_input));

    app->confirm = dialog_ex_alloc();
    dialog_ex_set_context(app->confirm, app);
    dialog_ex_set_result_callback(app->confirm, icaptain_confirm_result);
    view_set_previous_callback(dialog_ex_get_view(app->confirm), icaptain_back_to_main);
    view_dispatcher_add_view(
        app->view_dispatcher, ICaptainViewConfirm, dialog_ex_get_view(app->confirm));

    furi_hal_power_suppress_charge_enter();
    furi_hal_subghz_reset();
    furi_hal_subghz_load_custom_preset(icaptain_preset);
    radio_tune(app);
    FURI_LOG_I(TAG, "listening on %s", channels[app->channel].name);

    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);
    view_dispatcher_switch_to_view(app->view_dispatcher, ICaptainViewMain);
    view_dispatcher_run(app->view_dispatcher);

    if(app->base_mode) icaptain_set_base(app, false);
    if(app->settings_dirty) icaptain_settings_save(app);
    furi_hal_subghz_idle();
    furi_hal_subghz_sleep();
    furi_hal_power_suppress_charge_exit();

    view_dispatcher_remove_view(app->view_dispatcher, ICaptainViewMain);
    view_dispatcher_remove_view(app->view_dispatcher, ICaptainViewSettings);
    view_dispatcher_remove_view(app->view_dispatcher, ICaptainViewTextInput);
    view_dispatcher_remove_view(app->view_dispatcher, ICaptainViewConfirm);
    view_free(app->main_view);
    variable_item_list_free(app->settings);
    text_input_free(app->text_input);
    dialog_ex_free(app->confirm);
    view_dispatcher_free(app->view_dispatcher);
    furi_record_close(RECORD_GUI);
    furi_record_close(RECORD_NOTIFICATION);
    furi_mutex_free(app->mutex);
    free(app);
    return 0;
}
