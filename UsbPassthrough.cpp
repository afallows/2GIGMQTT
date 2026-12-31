#include "UsbPassthrough.h"

#include <Arduino.h>

#if USB_PASSTHROUGH_AVAILABLE
#include <USB.h>
#include <esp_log.h>
#include <tusb.h>

#include <algorithm>

#include "AppConfig.h"

namespace {
template <size_t N>
constexpr int countKnocks(const uint8_t (&bytes)[N]) {
    KnockDetector detector;
    int count = 0;
    for (const uint8_t value : bytes) count += detector.feed(value) ? 1 : 0;
    return count;
}

// Checked by the compiler on every build.
constexpr uint8_t kTwoKnocks[] = {0x7E, 0x01, 0x00, 0x01, 0xF1, 0xE1, 0x7E,
                                  0x7E, 0x01, 0x00, 0x01, 0xF1, 0xE1, 0x7E};
constexpr uint8_t kSharedFlag[] = {0x7E, 0x01, 0x00, 0x01, 0xF1, 0xE1, 0x7E,
                                   0x01, 0x00, 0x01, 0xF1, 0xE1, 0x7E};
constexpr uint8_t kAfterNoise[] = {'a',  '\r', 0x7E, 0x01, 0x7E, 0x01, 0x00,
                                   0x01, 0xF1, 0xE1, 0x7E};
constexpr uint8_t kBadCrc[] = {0x7E, 0x01, 0x00, 0x01, 0xF1, 0xE0, 0x7E};
constexpr uint8_t kResetFrame[] = {0x7E, 0x01, 0x00, 0x0B, 0xAB, 0x4E, 0x7E};
static_assert(countKnocks(kTwoKnocks) == 2);
static_assert(countKnocks(kSharedFlag) == 2);
static_assert(countKnocks(kAfterNoise) == 1);
static_assert(countKnocks(kBadCrc) == 0);
static_assert(countKnocks(kResetFrame) == 0);
}  // namespace

bool UsbPassthrough::hostConnected() { return tud_ready(); }

bool UsbPassthrough::requested() {
    // 115200 is what serial monitors open by default, so there only the
    // updater's knock counts. Data at any other rate is meant for the panel;
    // it is left in the buffer to be forwarded.
    if (Serial.available() > 0 &&
        Serial.baudRate() != AppConfig::kPassthroughDefaultBaud) {
        return true;
    }
    bool knocked = false;
    while (Serial.available() > 0) {
        if (knock_.feed(static_cast<uint8_t>(Serial.read()))) knocked = true;
    }
    if (knocked) updaterSession_ = true;
    return knocked;
}

void UsbPassthrough::begin() {
    // Nothing but panel bytes may reach the PC from here on.
    esp_log_level_set("*", ESP_LOG_NONE);
    // The PC can otherwise restart this board through DTR/RTS or by choosing
    // 1200 baud. During an update that could leave the panel unable to start.
    Serial.enableReboot(false);

    Serial1.end();
    line_ = LineSettings{AppConfig::kPassthroughDefaultBaud, SERIAL_8N1};
    readHostLine(line_);
    startUart();

    toHostCount_ = 0;
    toHostSent_ = 0;
    lastHostByteAt_ = millis();
}

bool UsbPassthrough::loop() {
    followHostLine();
    const bool sent = pumpHostToPanel();
    const bool received = pumpPanelToHost();

    // There is deliberately no automatic exit: returning to bridge mode during
    // an update could leave the panel unable to start.
    if (txAttached_ && !updaterSession_ &&
        millis() - lastHostByteAt_ >=
            AppConfig::kPassthroughTxReleaseMs) {
        releaseTx();
    }
    return sent || received;
}

bool UsbPassthrough::readHostLine(LineSettings& line) {
    cdc_line_coding_t coding;
    tud_cdc_n_get_line_coding(0, &coding);
    if (coding.bit_rate < AppConfig::kPassthroughMinBaud ||
        coding.bit_rate > AppConfig::kPassthroughMaxBaud ||
        coding.data_bits < 5 || coding.data_bits > 8 || coding.parity > 2) {
        return false;
    }
    // USB numbering: parity 0 none, 1 odd, 2 even; stop bits 0 is one, 1 is
    // one and a half, 2 is two.
    static constexpr uart_parity_t kParity[] = {
        UART_PARITY_DISABLE, UART_PARITY_ODD, UART_PARITY_EVEN};
    static constexpr uart_stop_bits_t kStopBits[] = {
        UART_STOP_BITS_1, UART_STOP_BITS_1_5, UART_STOP_BITS_2};
    if (coding.stop_bits > 2) return false;
    line.baud = coding.bit_rate;
    line.config = 0x8000000U | (static_cast<uint32_t>(coding.data_bits - 5) << 2) |
                  static_cast<uint32_t>(kParity[coding.parity]) |
                  (static_cast<uint32_t>(kStopBits[coding.stop_bits]) << 4);
    return true;
}

void UsbPassthrough::followHostLine() {
    LineSettings wanted = line_;
    if (!readHostLine(wanted) || (wanted.baud == line_.baud &&
                                  wanted.config == line_.config)) {
        return;
    }
    // A new rate is a new session, for example an updater closing and a
    // console opening. Finish what was sent at the old rate before changing it.
    updaterSession_ = false;
    if (txAttached_) releaseTx();
    Serial1.end();
    line_ = wanted;
    startUart();
}

void UsbPassthrough::startUart() {
    pinMode(AppConfig::kPanelTxPin, INPUT_PULLUP);
    txAttached_ = false;
    Serial1.setRxBufferSize(AppConfig::kPanelRxBufferSize);
    Serial1.setTxBufferSize(AppConfig::kPassthroughBufferSize);
    Serial1.begin(line_.baud, line_.config, AppConfig::kPanelRxPin, -1);
}

bool UsbPassthrough::pumpHostToPanel() {
    uint8_t buffer[512];
    bool moved = false;
    while (Serial.available() > 0) {
        // Take only what the UART can queue; the rest waits in the USB buffer,
        // which holds a whole update frame.
        const int space = Serial1.availableForWrite();
        if (space <= 0) break;
        const size_t count = Serial.read(
            buffer, std::min(sizeof(buffer), static_cast<size_t>(space)));
        if (count == 0) break;
        for (size_t index = 0; index < count; ++index) {
            if (knock_.feed(buffer[index])) updaterSession_ = true;
        }
        attachTx();
        Serial1.write(buffer, count);
        lastHostByteAt_ = millis();
        moved = true;
    }
    return moved;
}

bool UsbPassthrough::pumpPanelToHost() {
    if (toHostSent_ == toHostCount_) {
        toHostSent_ = 0;
        toHostCount_ = 0;
        if (Serial1.available() <= 0) return false;
        toHostCount_ = Serial1.read(toHost_, sizeof(toHost_));
        if (toHostCount_ == 0) return false;
    }
    // Written to the USB stack directly: Serial discards output unless the PC
    // raises DTR, which plain three-wire serial programs do not.
    const uint32_t space = tud_cdc_n_write_available(0);
    if (space == 0) {
        tud_cdc_n_write_flush(0);
        return false;
    }
    const uint32_t sent = tud_cdc_n_write(
        0, toHost_ + toHostSent_,
        std::min<uint32_t>(toHostCount_ - toHostSent_, space));
    tud_cdc_n_write_flush(0);
    toHostSent_ += sent;
    return sent > 0;
}

void UsbPassthrough::attachTx() {
    if (txAttached_) return;
    Serial1.setPins(-1, AppConfig::kPanelTxPin);
    txAttached_ = true;
    // Let the line idle high for two character times so the panel cannot
    // mistake the hand-over for a start bit.
    delayMicroseconds(200);
}

void UsbPassthrough::releaseTx() {
    // An idle transmitter holds off the panel's 345 MHz receiver, which shares
    // this line, so let go of it when a console is quiet. The weak pull-up keeps
    // the line idle. Never done during an update: letting go puts a stray byte
    // on the receive side, and a slow erase could be replying just then.
    Serial1.flush(true);
    pinMode(AppConfig::kPanelTxPin, INPUT_PULLUP);
    txAttached_ = false;
}

#else

bool UsbPassthrough::hostConnected() { return false; }
bool UsbPassthrough::requested() { return false; }
void UsbPassthrough::begin() {}
bool UsbPassthrough::loop() { return false; }

#endif
