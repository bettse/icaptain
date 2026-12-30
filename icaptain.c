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
#include <dialogs/dialogs.h>
#include <toolbox/path.h>
#include <flipper_format/flipper_format.h>
#include <notification/notification_messages.h>
#include <cc1101_regs.h>

#define TAG "iCaptain"

#define SETTINGS_PATH    APP_DATA_PATH("settings.conf")
#define SETTINGS_HEADER  "iCaptain settings"
#define SETTINGS_VERSION 1
#define WELCOME_LEN      8
#define WELCOME_DEFAULT  "ICAPTAIN"

// Saved remotes: one small text file each, like the Flipper's .nfc or .rfid
#define REMOTE_DIR       EXT_PATH("apps_data/icaptain/remotes")
#define REMOTE_EXT       ".iclicker"
#define REMOTE_HEADER    "iClicker remote"
#define REMOTE_VERSION   1
#define REMOTE_NAME_LEN  20
#define REMOTE_MODEL_V2   "iClicker 2"
#define REMOTE_MODEL_ANY  "unknown"

// Module callbacks (list item chosen, text entered, dialog button) run while
// the module's view model is locked. Blocking there (a file browser, an SD
// write) can deadlock: the GUI thread waits for that lock to redraw, and
// whatever we are waiting on needs the GUI. So the callbacks only post one of
// these events and the work happens in icaptain_custom_event.
typedef enum {
    ICaptainEventEditWelcome,
    ICaptainEventWelcomeEntered,
    ICaptainEventSaveRemote,
    ICaptainEventNameEntered,
    ICaptainEventBrowseRemotes,
    ICaptainEventBaseConfirmed,
    ICaptainEventBaseCancelled,
} ICaptainEvent;

typedef enum {
    ICaptainViewMain,
    ICaptainViewSettings,
    ICaptainViewTextInput,
    ICaptainViewConfirm,
    ICaptainViewEmulate,
} ICaptainView;

#define RX_LEN      6 // third sync byte + 5 byte packet
#define RX_LEN_NUM  16 // numeric answers are 12 bytes; capture a few extra
#define RX_LEN_LONG 19 // short answers are 15 bytes; capture a few extra
#define RX_FIFO_MAX 26 // longest read: an emulated text answer (22) + RSSI and LQI
#define TX_MAX      24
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
    VariableItem* save_item;
    View* emulate_view;
    TextInput* text_input;
    DialogEx* confirm;
    char welcome[WELCOME_LEN + 1]; // text the base shows on the remote's LCD
    char welcome_edit[WELCOME_LEN + 1];
    char confirm_text[64];
    char base_tx_text[16];
    char heard_text[12];
    char name_edit[REMOTE_NAME_LEN + 1];

    // The last remote heard, of any packet type: what "Save remote" saves
    bool has_heard;
    uint8_t heard_id[4];
    bool heard_is_v2; // seen sending a numeric or text answer, which only an iClicker 2 can

    // A loaded remote being emulated
    char emu_name[REMOTE_NAME_LEN + 1];
    uint8_t emu_id[4];
    bool emu_is_v2;
    uint8_t emu_answer; // 0-4 for A-E
    uint8_t emu_type; // 0 A-E, 1 numeric, 2 text: what the base last said it wants
    uint8_t emu_entry[8]; // numeric or text entry, as indexes into the type's character set
    uint8_t emu_cursor;
    const char* emu_status;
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

static uint8_t cc_read_reg(uint8_t reg) {
    uint8_t tx[2] = {reg | CC1101_READ, 0};
    uint8_t rx[2] = {0};
    cc_trx(tx, rx, 2);
    return rx[1];
}

static void cc_write_burst(uint8_t reg, const uint8_t* data, uint8_t size) {
    uint8_t tx[1 + 4] = {reg | CC1101_BURST};
    uint8_t rx[1 + 4] = {0};
    furi_check(size <= 4);
    memcpy(tx + 1, data, size);
    cc_trx(tx, rx, 1 + size);
}

// A frequency the radio can jump to in about 0.1 ms: the FREQ registers plus
// the synthesizer calibration it got there. Jumping the normal way costs a
// calibration, about 0.7 ms, which is too slow to catch a base's ACK.
typedef struct {
    uint8_t freq[3];
    uint8_t fscal[3];
} RadioPreset;

static void radio_preset_learn(RadioPreset* preset, uint32_t hz) {
    furi_hal_subghz_idle();
    furi_hal_subghz_set_frequency_and_path(hz); // calibrates
    preset->freq[0] = cc_read_reg(CC1101_FREQ2);
    preset->freq[1] = cc_read_reg(CC1101_FREQ1);
    preset->freq[2] = cc_read_reg(CC1101_FREQ0);
    preset->fscal[0] = cc_read_reg(CC1101_FSCAL3);
    preset->fscal[1] = cc_read_reg(CC1101_FSCAL2);
    preset->fscal[2] = cc_read_reg(CC1101_FSCAL1);
}

static void radio_preset_apply(const RadioPreset* preset) {
    cc_write_burst(CC1101_FREQ2, preset->freq, 3);
    cc_write_burst(CC1101_FSCAL3, preset->fscal, 3);
}

// The fastest we can go from "packet sent" to listening on another frequency:
// one SPI session, watching the chip status byte until the transmitter is
// idle, then two burst writes and the RX strobe. Each separate transaction
// through cc_trx costs about 85 us, which adds up to too long for an ACK
// that starts a few hundred microseconds after the packet ends.
static void cc_cs_pulse(void) {
    furi_hal_gpio_write(spi->cs, true);
    furi_hal_gpio_write(spi->cs, false);
}

static void radio_fast_rx_after_tx(const RadioPreset* preset, uint8_t mdmcfg2) {
    uint8_t rx[8];
    furi_hal_spi_acquire(spi);
    FuriHalCortexTimer timer = furi_hal_cortex_timer_get(20000);
    bool sent = false;
    while(!furi_hal_cortex_timer_is_expired(timer)) {
        uint8_t nop = CC1101_STROBE_SNOP;
        uint8_t status = 0;
        furi_hal_spi_bus_trx(spi, &nop, &status, 1, 10);
        cc_cs_pulse();
        uint8_t state = (status >> 4) & 0x7; // 0 idle, 2 TX
        if(state == 2) sent = true;
        if(sent && state == 0) break;
    }
    // FREQ2 FREQ1 FREQ0 MDMCFG4 MDMCFG3 MDMCFG2 are consecutive registers
    const uint8_t a[7] = {
        CC1101_FREQ2 | CC1101_BURST,
        preset->freq[0],
        preset->freq[1],
        preset->freq[2],
        0x0C, // MDMCFG4, as in icaptain_preset
        0x80, // MDMCFG3
        mdmcfg2};
    furi_hal_spi_bus_trx(spi, (uint8_t*)a, rx, sizeof(a), 10);
    cc_cs_pulse();
    const uint8_t b[4] = {
        CC1101_FSCAL3 | CC1101_BURST, preset->fscal[0], preset->fscal[1], preset->fscal[2]};
    furi_hal_spi_bus_trx(spi, (uint8_t*)b, rx, sizeof(b), 10);
    cc_cs_pulse();
    uint8_t srx = CC1101_STROBE_SRX;
    furi_hal_spi_bus_trx(spi, &srx, rx, 1, 10);
    furi_hal_spi_release(spi);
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

// Send one packet and leave the radio idle.
// On air: [AA preamble] sync1 sync0 data...
// No region check here: the firmware's table is not consulted, so picking
// a channel whose frequencies are legal where you are is up to the user.
static void radio_send(uint32_t freq, uint8_t sync1, uint8_t sync0, const uint8_t* data, uint8_t size) {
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
}

// Go back to listening for remotes on the current channel.
static void radio_listen(ICaptain* app) {
    furi_hal_subghz_idle();
    cc_write_reg(CC1101_SYNC1, 0x85);
    cc_write_reg(CC1101_SYNC0, 0x85);
    cc_write_reg(CC1101_PKTLEN, app->rx_len);
    furi_hal_subghz_set_frequency_and_path(channels[app->channel].remote_tx);
    furi_hal_subghz_flush_rx();
    furi_hal_subghz_rx();
}

// Send one packet as the base (on the base -> remote frequency), then listen again.
static void radio_tx(ICaptain* app, uint8_t sync1, uint8_t sync0, const uint8_t* data, uint8_t size) {
    radio_send(channels[app->channel].base_tx, sync1, sync0, data, size);
    radio_listen(app);
}

// ---- iClicker protocol (ported from iSkipper) ----------------------------

static void iclicker_encode_id(const uint8_t* id, uint8_t* e) {
    e[0] = ((id[0] >> 5) & 0x4) | ((id[0] << 3) & 0xf8) | (id[1] >> 7);
    e[1] = ((id[1] << 1) & 0xfc) | ((id[0] >> 6) & 0x01);
    e[2] = (id[1] << 7) | ((id[0] >> 5) & 0x01) | ((id[2] >> 1) & 0x7c);
    e[3] = ((id[2] & 0x7) << 5) | ((id[2] & 0x1) << 4);
}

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

    uint8_t id[4];
    iclicker_decode_id(p, id);
    // An A-E packet says nothing about the model, so only forget what we
    // knew if this is a different remote
    if(memcmp(id, app->heard_id, 4) != 0) app->heard_is_v2 = false;
    memcpy(app->heard_id, id, 4);
    app->has_heard = true;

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
                memcpy(app->heard_id, app->entry_id, 4);
                app->has_heard = true;
                app->heard_is_v2 = true;
                app->entries++;
                notification_message(app->notifications, &sequence_blink_green_10);
                memcpy(ack_for, p, 4);
                ack = true;
                updated = true;
            }
        } else if(icaptain_handle_short(app, buf, rssi)) {
            // A ping (the Refresh button) gets an ACK like any answer, as on
            // a real base: the ACK's form is how the remote learns the
            // question type. Replying with a welcome packet instead leaves
            // an iClicker 2 showing NO BASE.
            if(is_ping || app->rx_len == RX_LEN) {
                memcpy(ack_for, p, 4);
                ack = true;
            }
            updated = true;
        }
        furi_mutex_release(app->mutex);
    }

    if(app->base_mode && ack) icaptain_send_ack(app, ack_for);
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

    if(app->has_heard) {
        snprintf(
            app->heard_text,
            sizeof(app->heard_text),
            "%02X%02X%02X%02X",
            app->heard_id[0],
            app->heard_id[1],
            app->heard_id[2],
            app->heard_id[3]);
    } else {
        strlcpy(app->heard_text, "none yet", sizeof(app->heard_text));
    }
    variable_item_set_current_value_text(app->save_item, app->heard_text);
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

static void icaptain_welcome_entered_cb(void* ctx) {
    ICaptain* app = ctx;
    view_dispatcher_send_custom_event(app->view_dispatcher, ICaptainEventWelcomeEntered);
}

static void icaptain_welcome_entered(ICaptain* app) {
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

// ---- Saved remotes ----------------------------------------------------------
//
// A saved remote is a FlipperFormat text file in REMOTE_DIR:
//
//   Filetype: iClicker remote
//   Version: 1
//   ID: AC 34 91 09        the 8 digits printed on the back of the remote
//   Channel: CB            where it was heard; loading switches to it
//   Model: iClicker 2      "iClicker 2" once it has been seen sending a numeric
//                          or text answer, otherwise "unknown" (the packet has
//                          no model field, and A-E looks the same from all of
//                          them). Optional; edit by hand if you know better.
//
// The file name is the remote's name.

static bool icaptain_remote_write(ICaptain* app, const char* name) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    storage_simply_mkdir(storage, EXT_PATH("apps_data/icaptain"));
    storage_simply_mkdir(storage, REMOTE_DIR);
    FuriString* path = furi_string_alloc_printf("%s/%s%s", REMOTE_DIR, name, REMOTE_EXT);
    FlipperFormat* file = flipper_format_file_alloc(storage);
    bool ok = false;
    do {
        if(!flipper_format_file_open_always(file, furi_string_get_cstr(path))) break;
        if(!flipper_format_write_header_cstr(file, REMOTE_HEADER, REMOTE_VERSION)) break;
        if(!flipper_format_write_hex(file, "ID", app->heard_id, 4)) break;
        if(!flipper_format_write_string_cstr(file, "Channel", channels[app->channel].name)) break;
        if(!flipper_format_write_string_cstr(
               file, "Model", app->heard_is_v2 ? REMOTE_MODEL_V2 : REMOTE_MODEL_ANY))
            break;
        ok = true;
    } while(false);
    if(!ok) FURI_LOG_E(TAG, "could not save %s", furi_string_get_cstr(path));
    flipper_format_free(file);
    furi_string_free(path);
    furi_record_close(RECORD_STORAGE);
    return ok;
}

static bool icaptain_remote_read(ICaptain* app, const char* path) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    FlipperFormat* file = flipper_format_file_alloc(storage);
    FuriString* text = furi_string_alloc();
    bool ok = false;
    do {
        if(!flipper_format_file_open_existing(file, path)) break;
        uint32_t version = 0;
        if(!flipper_format_read_header(file, text, &version)) break;
        if(furi_string_cmp_str(text, REMOTE_HEADER) != 0 || version != REMOTE_VERSION) break;
        uint8_t id[4];
        if(!flipper_format_read_hex(file, "ID", id, 4)) break;
        if((id[0] ^ id[1] ^ id[2]) != id[3]) break; // the 4th byte is a check byte
        memcpy(app->emu_id, id, 4);
        if(flipper_format_read_string(file, "Channel", text)) {
            for(uint8_t i = 0; i < CHANNEL_COUNT; i++) {
                if(furi_string_cmp_str(text, channels[i].name) == 0) app->channel = i;
            }
        }
        app->emu_is_v2 = flipper_format_read_string(file, "Model", text) &&
                         furi_string_cmp_str(text, REMOTE_MODEL_V2) == 0;
        ok = true;
    } while(false);
    furi_string_free(text);
    flipper_format_free(file);
    furi_record_close(RECORD_STORAGE);
    return ok;
}

static bool icaptain_name_validator(const char* text, FuriString* error, void* ctx) {
    UNUSED(ctx);
    if(strlen(text) == 0) {
        furi_string_set(error, "Give it a name");
        return false;
    }
    return true;
}

static void icaptain_name_entered_cb(void* ctx) {
    ICaptain* app = ctx;
    view_dispatcher_send_custom_event(app->view_dispatcher, ICaptainEventNameEntered);
}

static void icaptain_name_entered(ICaptain* app) {
    bool ok = icaptain_remote_write(app, app->name_edit);
    notification_message(app->notifications, ok ? &sequence_success : &sequence_error);
    view_dispatcher_switch_to_view(app->view_dispatcher, ICaptainViewSettings);
}

static void icaptain_remote_save_prompt(ICaptain* app) {
    if(!app->has_heard) {
        notification_message(app->notifications, &sequence_error);
        return;
    }
    snprintf(
        app->name_edit,
        sizeof(app->name_edit),
        "Remote_%02X%02X%02X%02X",
        app->heard_id[0],
        app->heard_id[1],
        app->heard_id[2],
        app->heard_id[3]);
    text_input_reset(app->text_input);
    text_input_set_header_text(app->text_input, "Name this remote");
    text_input_set_validator(app->text_input, icaptain_name_validator, app);
    text_input_set_result_callback(
        app->text_input, icaptain_name_entered_cb, app, app->name_edit, sizeof(app->name_edit), false);
    view_dispatcher_switch_to_view(app->view_dispatcher, ICaptainViewTextInput);
}

static void icaptain_redraw_emulate(ICaptain* app);

static void icaptain_remote_browse(ICaptain* app) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    storage_simply_mkdir(storage, EXT_PATH("apps_data/icaptain"));
    storage_simply_mkdir(storage, REMOTE_DIR);
    furi_record_close(RECORD_STORAGE);

    DialogsApp* dialogs = furi_record_open(RECORD_DIALOGS);
    DialogsFileBrowserOptions options;
    dialog_file_browser_set_basic_options(&options, REMOTE_EXT, NULL);
    options.base_path = REMOTE_DIR;
    options.hide_ext = true;
    FuriString* path = furi_string_alloc_set(REMOTE_DIR);
    bool picked = dialog_file_browser_show(dialogs, path, path, &options);
    furi_record_close(RECORD_DIALOGS);

    if(picked && icaptain_remote_read(app, furi_string_get_cstr(path))) {
        FuriString* name = furi_string_alloc();
        path_extract_filename(path, name, true);
        strlcpy(app->emu_name, furi_string_get_cstr(name), sizeof(app->emu_name));
        furi_string_free(name);
        // One radio can't be the base and a remote at once
        if(app->base_mode) icaptain_set_base(app, false);
        app->emu_status = "OK sends, hold OK asks base";
        app->emu_type = 0;
        radio_listen(app); // the file may have changed the channel
        view_dispatcher_switch_to_view(app->view_dispatcher, ICaptainViewEmulate);
    } else if(picked) {
        notification_message(app->notifications, &sequence_error);
    }
    furi_string_free(path);
}

// ---- Emulating a saved remote -------------------------------------------------

// What the base said in reply to a packet we sent as a remote.
typedef enum {
    EmuReplyNone, // nothing heard
    EmuReplyEcho, // our packet echoed back: a multiple choice question, answer taken
    EmuReplyClosed,
    EmuReplyChoice, // the n / nn form, n = 2
    EmuReplyNumeric, // n = 3
    EmuReplyText, // n = B
    EmuReplyOther,
} EmuReply;

#define EMU_LEAD     7 // AA AA AA AA 85 85 85
#define EMU_BODY_MAX 15

// Send one packet the way a remote does: up to three times, listening for the
// base's ACK on the other frequency after each. `body` is everything after
// the 85 85 85 sync, starting with the four encoded ID bytes. Blocks for up
// to about 150 ms.
//
// The base ACKs an open poll within a few hundred microseconds, on a
// frequency 5-13 MHz away, so the turnaround has to be fast. Both frequencies
// are calibrated up front and automatic calibration is turned off; and the
// packet is sent with the radio's own preamble and sync switched off (they go
// in the FIFO as data), so the sync word and packet length can already be
// set for the ACK. Checked against a real base, firmware 6.02.
static EmuReply icaptain_emulate_exchange(ICaptain* app, const uint8_t* body, uint8_t body_len) {
    const IClickerChannel* ch = &channels[app->channel];
    const uint8_t* e = body;
    const uint8_t len = EMU_LEAD + body_len; // also the RX length; the extra bytes are noise
    uint8_t packet[EMU_LEAD + EMU_BODY_MAX] = {0xAA, 0xAA, 0xAA, 0xAA, 0x85, 0x85, 0x85};
    furi_check(body_len <= EMU_BODY_MAX);
    memcpy(packet + EMU_LEAD, body, body_len);
    // The base swaps 0x55 / 0x00 in the first byte for 0x99 / 0x66
    const uint8_t sync1 = e[0] == 0x55 ? 0x99 : e[0] == 0x00 ? 0x66 : e[0];

    RadioPreset rx_preset, tx_preset;
    radio_preset_learn(&rx_preset, ch->base_tx);
    radio_preset_learn(&tx_preset, ch->remote_tx);
    furi_hal_subghz_idle();
    cc_write_reg(CC1101_MCSM0, 0x08); // no automatic calibration
    // The ACK is 55 55 55 E0 E1 ...: sync on E0 E1 and look at what follows
    cc_write_reg(CC1101_SYNC1, sync1);
    cc_write_reg(CC1101_SYNC0, e[1]);
    cc_write_reg(CC1101_PKTLEN, len);

    EmuReply reply = EmuReplyNone;
    for(uint8_t attempt = 0; attempt < 3 && reply == EmuReplyNone; attempt++) {
        radio_preset_apply(&tx_preset);
        cc_write_reg(CC1101_MDMCFG2, 0x00); // 2-FSK, no preamble or sync added
        furi_hal_subghz_flush_tx();
        cc_write_fifo(packet, len);
        cc_strobe(CC1101_STROBE_STX);
        radio_fast_rx_after_tx(&rx_preset, 0x02); // 0x02: sync on 16/16 bits again

        FuriHalCortexTimer timer = furi_hal_cortex_timer_get(45000);
        while(reply == EmuReplyNone && !furi_hal_cortex_timer_is_expired(timer)) {
            uint8_t rxbytes = cc_read_status(CC1101_STATUS_RXBYTES);
            if(rxbytes & 0x80) break;
            if((rxbytes & 0x7F) < len + 2) continue;
            uint8_t ack[RX_FIFO_MAX]; // + RSSI and LQI
            cc_read_fifo(ack, len + 2);
            FURI_LOG_I(TAG, "ack? %02X %02X %02X", ack[0], ack[1], ack[2]);
            const uint8_t n = ack[1] & 0x0F;
            if(ack[0] == e[2] && ack[1] == e[3]) {
                reply = EmuReplyEcho;
            } else if(ack[0] == (uint8_t)~e[2] && (ack[1] & 0xF0) == (e[3] & 0xF0) &&
                      ack[2] == ((n << 4) | n)) {
                reply = n == 0x6 ? EmuReplyClosed :
                        n == 0x2 ? EmuReplyChoice :
                        n == 0x3 ? EmuReplyNumeric :
                        n == 0xB ? EmuReplyText :
                                   EmuReplyOther;
            }
        }
        furi_hal_subghz_idle();
        furi_hal_subghz_flush_rx();
    }
    cc_write_reg(CC1101_MCSM0, 0x18);
    cc_write_reg(CC1101_MDMCFG2, 0x02);
    radio_listen(app);
    return reply;
}

static const char* const emu_charset[3] = {
    "",
    " 0123456789.-E^", // numeric
    " ABCDEFGHIJKLMNOPQRSTUVWXYZ", // text; codes for digits and symbols aren't known yet
};
static const char* const emu_type_name[3] = {"A-E", "Num", "Text"};

// Turn a reply into what the user sees, and follow the base's question type
// the way a real remote does. `sent` is the type of the packet just sent.
static void icaptain_emulate_result(ICaptain* app, EmuReply reply, uint8_t sent, bool was_ping) {
    uint8_t wants = app->emu_type;
    bool accepted = false;
    switch(reply) {
    case EmuReplyNone:
        app->emu_status = "No base answered";
        break;
    case EmuReplyClosed:
        app->emu_status = "Poll is closed";
        break;
    case EmuReplyEcho:
    case EmuReplyChoice:
        wants = 0;
        accepted = sent == 0;
        break;
    case EmuReplyNumeric:
        wants = 1;
        accepted = sent == 1;
        break;
    case EmuReplyText:
        wants = 2;
        accepted = sent == 2;
        break;
    default:
        app->emu_status = "Base wants a type I don't know";
        break;
    }
    if(reply != EmuReplyNone && reply != EmuReplyClosed && reply != EmuReplyOther) {
        if(!app->emu_is_v2 && wants != 0) {
            // A five button remote can't answer these
            app->emu_status = wants == 1 ? "Base wants a number" : "Base wants text";
            accepted = false;
        } else {
            if(wants != app->emu_type) {
                app->emu_type = wants;
                memset(app->emu_entry, 0, sizeof(app->emu_entry));
                app->emu_cursor = 0;
            }
            app->emu_status = was_ping          ? (wants == 0 ? "Base wants A-E" :
                                                   wants == 1 ? "Base wants a number" :
                                                                "Base wants text") :
                              accepted          ? "Accepted" :
                              wants == 0        ? "Base wants A-E" :
                              wants == 1        ? "Base wants a number" :
                                                  "Base wants text";
        }
    }
    notification_message(
        app->notifications, (accepted || (was_ping && reply != EmuReplyNone)) ? &sequence_success : &sequence_error);
}

// The Refresh button: a ping, which the base answers like any other packet.
static void icaptain_emulate_refresh(ICaptain* app) {
    uint8_t body[5];
    iclicker_encode_id(app->emu_id, body);
    body[3] = (body[3] & 0xF0) | 0x2;
    body[4] = (uint8_t)(body[0] + body[1] + body[2] + body[3]);
    icaptain_emulate_result(app, icaptain_emulate_exchange(app, body, 5), 0xFF, true);
}

static void icaptain_emulate_send(ICaptain* app) {
    uint8_t body[EMU_BODY_MAX];
    iclicker_encode_id(app->emu_id, body);
    uint8_t len;

    if(app->emu_type == 0) {
        static const uint8_t answer_nibble[5] = {0x1, 0x5, 0xD, 0xE, 0xA};
        body[3] = (body[3] & 0xF0) | answer_nibble[app->emu_answer];
        body[4] = (uint8_t)(body[0] + body[1] + body[2] + body[3]);
        len = 5;
    } else {
        // Trailing blanks don't count; a blank in the middle has no known code
        const char* set = emu_charset[app->emu_type];
        uint8_t count = 8;
        while(count && app->emu_entry[count - 1] == 0) count--;
        if(count == 0) {
            app->emu_status = "Nothing entered";
            return;
        }
        for(uint8_t i = 0; i < count; i++) {
            if(app->emu_entry[i] == 0) {
                app->emu_status = "No gaps, please";
                return;
            }
        }
        if(app->emu_type == 1) {
            // 8 nibbles: 1 unused, 2-B digits, C 'E', D '-', E '^'. The point
            // takes no nibble: a mask in the next byte says which character
            // it follows, and only positions 1-3 are understood.
            uint8_t nibbles[8] = {1, 1, 1, 1, 1, 1, 1, 1};
            uint8_t n = 0, mask = 0;
            for(uint8_t i = 0; i < count; i++) {
                char c = set[app->emu_entry[i]];
                if(c == '.') {
                    if(n < 1 || n > 3 || mask) {
                        app->emu_status = "Point: after digit 1-3 only";
                        return;
                    }
                    mask = 0x8 >> n;
                } else {
                    nibbles[n++] = c == 'E' ? 0xC : c == '-' ? 0xD : c == '^' ? 0xE : (c - '0' + 2);
                }
            }
            if(n == 1 && nibbles[0] == 2 && !mask) mask = 0x4; // a real remote sends 0 as "0."
            body[3] = (body[3] & 0xF0) | 0x3;
            body[4] = 0x33;
            for(uint8_t i = 0; i < 4; i++) body[5 + i] = (nibbles[i * 2] << 4) | nibbles[i * 2 + 1];
            body[9] = (mask << 4) | 0x0F;
            uint16_t crc = iclicker_crc16(body, 10);
            body[10] = crc >> 8;
            body[11] = crc & 0xFF;
            len = 12;
        } else {
            body[3] = (body[3] & 0xF0) | 0xB;
            body[4] = 0xBB;
            for(uint8_t i = 0; i < 8; i++) {
                body[5 + i] = i < count ? (0x03 + app->emu_entry[i] - 1) : 0x01;
            }
            uint16_t crc = iclicker_crc16(body, 13);
            body[13] = crc >> 8;
            body[14] = crc & 0xFF;
            len = 15;
        }
    }
    icaptain_emulate_result(app, icaptain_emulate_exchange(app, body, len), app->emu_type, false);
}

static void icaptain_draw_emulate(Canvas* canvas, void* model) {
    ICaptain* app = ((ICaptainMainModel*)model)->app;
    char line[40];
    canvas_clear(canvas);

    canvas_set_font(canvas, FontPrimary);
    snprintf(line, sizeof(line), "%.14s", app->emu_name);
    canvas_draw_str(canvas, 1, 9, line);
    canvas_set_font(canvas, FontSecondary);
    snprintf(line, sizeof(line), "%s  %s", emu_type_name[app->emu_type], channels[app->channel].name);
    canvas_draw_str_aligned(canvas, 126, 2, AlignRight, AlignTop, line);
    canvas_draw_line(canvas, 0, 11, 127, 11);

    snprintf(
        line,
        sizeof(line),
        "%02X%02X%02X%02X",
        app->emu_id[0],
        app->emu_id[1],
        app->emu_id[2],
        app->emu_id[3]);
    canvas_draw_str(canvas, 0, 21, line);
    canvas_draw_str_aligned(
        canvas, 127, 21, AlignRight, AlignBottom, app->emu_is_v2 ? REMOTE_MODEL_V2 : "model unknown");

    canvas_set_font(canvas, FontPrimary);
    if(app->emu_type == 0) {
        for(uint8_t i = 0; i < 5; i++) {
            const uint8_t x = i * 26;
            if(i == app->emu_answer) {
                canvas_draw_rbox(canvas, x, 24, 24, 14, 2);
                canvas_set_color(canvas, ColorWhite);
            } else {
                canvas_draw_rframe(canvas, x, 24, 24, 14, 2);
            }
            const char letter[2] = {'A' + i, 0};
            canvas_draw_str_aligned(canvas, x + 12, 31, AlignCenter, AlignCenter, letter);
            canvas_set_color(canvas, ColorBlack);
        }
    } else {
        // Eight character cells, the one under the cursor inverted. Up/Down
        // change the character, like the arrows on the real remote.
        const char* set = emu_charset[app->emu_type];
        for(uint8_t i = 0; i < 8; i++) {
            const uint8_t x = 4 + i * 15;
            if(i == app->emu_cursor) {
                canvas_draw_box(canvas, x, 24, 13, 14);
                canvas_set_color(canvas, ColorWhite);
            } else {
                canvas_draw_line(canvas, x, 37, x + 12, 37);
            }
            const char c[2] = {set[app->emu_entry[i]], 0};
            canvas_draw_str_aligned(canvas, x + 6, 31, AlignCenter, AlignCenter, c);
            canvas_set_color(canvas, ColorBlack);
        }
    }

    canvas_set_font(canvas, FontSecondary);
    if(app->emu_status) {
        canvas_draw_str_aligned(canvas, 64, 45, AlignCenter, AlignCenter, app->emu_status);
    }
    elements_button_left(canvas, "Prev");
    elements_button_center(canvas, "Send");
    elements_button_right(canvas, "Next");
}

static void icaptain_redraw_emulate(ICaptain* app) {
    with_view_model(app->emulate_view, ICaptainMainModel * model, { UNUSED(model); }, true);
}

static bool icaptain_input_emulate(InputEvent* event, void* ctx) {
    ICaptain* app = ctx;
    const bool is_short = event->type == InputTypeShort;
    const bool is_repeat = event->type == InputTypeRepeat;
    const bool step = is_short || is_repeat;
    const bool entry = app->emu_type != 0;

    if(event->key == InputKeyOk && is_short) {
        icaptain_emulate_send(app);
    } else if(event->key == InputKeyOk && event->type == InputTypeLong) {
        // Like the remote's Refresh button: ask the base what it wants
        icaptain_emulate_refresh(app);
    } else if(!entry && event->key == InputKeyRight && step) {
        app->emu_answer = (app->emu_answer + 1) % 5;
    } else if(!entry && event->key == InputKeyLeft && step) {
        app->emu_answer = (app->emu_answer + 4) % 5;
    } else if(!entry && event->key == InputKeyUp && step) {
        icaptain_set_channel(app, app->channel + 1);
    } else if(!entry && event->key == InputKeyDown && step) {
        icaptain_set_channel(app, app->channel + CHANNEL_COUNT - 1);
    } else if(entry && event->key == InputKeyRight && step) {
        app->emu_cursor = (app->emu_cursor + 1) % 8;
    } else if(entry && event->key == InputKeyLeft && step) {
        app->emu_cursor = (app->emu_cursor + 7) % 8;
    } else if(entry && (event->key == InputKeyUp || event->key == InputKeyDown) && step) {
        const uint8_t size = strlen(emu_charset[app->emu_type]);
        uint8_t* c = &app->emu_entry[app->emu_cursor];
        *c = (*c + (event->key == InputKeyUp ? 1 : size - 1)) % size;
    } else {
        return false;
    }
    icaptain_redraw_emulate(app);
    return true;
}

static void icaptain_settings_enter(void* ctx, uint32_t index) {
    ICaptain* app = ctx;
    // channel, answer type and base TX (0, 1, 3) have nothing to open
    if(index == 2) {
        view_dispatcher_send_custom_event(app->view_dispatcher, ICaptainEventEditWelcome);
    } else if(index == 4) {
        view_dispatcher_send_custom_event(app->view_dispatcher, ICaptainEventSaveRemote);
    } else if(index == 5) {
        view_dispatcher_send_custom_event(app->view_dispatcher, ICaptainEventBrowseRemotes);
    }
}

static void icaptain_welcome_edit(ICaptain* app) {
    text_input_reset(app->text_input);
    strlcpy(app->welcome_edit, app->welcome, sizeof(app->welcome_edit));
    text_input_set_header_text(app->text_input, "Welcome text (8 max)");
    text_input_set_validator(app->text_input, icaptain_welcome_validator, app);
    text_input_set_minimum_length(app->text_input, 0);
    text_input_set_result_callback(
        app->text_input,
        icaptain_welcome_entered_cb,
        app,
        app->welcome_edit,
        sizeof(app->welcome_edit),
        false);
    view_dispatcher_switch_to_view(app->view_dispatcher, ICaptainViewTextInput);
}

// ---- Starting the base ------------------------------------------------------

static void icaptain_confirm_result(DialogExResult result, void* ctx) {
    ICaptain* app = ctx;
    view_dispatcher_send_custom_event(
        app->view_dispatcher,
        result == DialogExResultRight ? ICaptainEventBaseConfirmed : ICaptainEventBaseCancelled);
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

static bool icaptain_custom_event(void* ctx, uint32_t event) {
    ICaptain* app = ctx;
    switch(event) {
    case ICaptainEventEditWelcome:
        icaptain_welcome_edit(app);
        break;
    case ICaptainEventWelcomeEntered:
        icaptain_welcome_entered(app);
        break;
    case ICaptainEventSaveRemote:
        icaptain_remote_save_prompt(app);
        break;
    case ICaptainEventNameEntered:
        icaptain_name_entered(app);
        break;
    case ICaptainEventBrowseRemotes:
        icaptain_remote_browse(app);
        break;
    case ICaptainEventBaseConfirmed:
        icaptain_set_base(app, true);
        view_dispatcher_switch_to_view(app->view_dispatcher, ICaptainViewMain);
        break;
    case ICaptainEventBaseCancelled:
        view_dispatcher_switch_to_view(app->view_dispatcher, ICaptainViewMain);
        break;
    default:
        return false;
    }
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
    view_dispatcher_set_custom_event_callback(app->view_dispatcher, icaptain_custom_event);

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
    app->save_item = variable_item_list_add(app->settings, "Save remote", 1, NULL, app);
    variable_item_list_add(app->settings, "Saved remotes", 1, NULL, app);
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

    app->emulate_view = view_alloc();
    view_allocate_model(app->emulate_view, ViewModelTypeLockFree, sizeof(ICaptainMainModel));
    with_view_model(app->emulate_view, ICaptainMainModel * model, { model->app = app; }, false);
    view_set_context(app->emulate_view, app);
    view_set_draw_callback(app->emulate_view, icaptain_draw_emulate);
    view_set_input_callback(app->emulate_view, icaptain_input_emulate);
    view_set_previous_callback(app->emulate_view, icaptain_back_to_settings);
    view_dispatcher_add_view(app->view_dispatcher, ICaptainViewEmulate, app->emulate_view);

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
    view_dispatcher_remove_view(app->view_dispatcher, ICaptainViewEmulate);
    view_free(app->emulate_view);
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
