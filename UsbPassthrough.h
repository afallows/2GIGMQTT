#pragma once

#include <stddef.h>
#include <stdint.h>

// Passthrough needs the TinyUSB port: the hardware CDC port cannot report the
// PC's baud rate or stop the PC from restarting this board. Other builds leave
// the feature out and otherwise work normally.
#if !ARDUINO_USB_MODE && ARDUINO_USB_CDC_ON_BOOT
#define USB_PASSTHROUGH_AVAILABLE 1
#else
#define USB_PASSTHROUGH_AVAILABLE 0
#endif

// Recognizes one of the GC2 updater's fixed seven-byte frames in the USB
// stream. 0x7E is escaped inside frames, so firmware data can never match.
class FrameDetector {
  public:
    // "Knock": repeated about every 30 ms while the panel is power-cycled, so
    // missing the first few is harmless.
    static constexpr uint8_t kConnect = 0x01;
    // Sent (twice) at the end of an update; the panel then restarts.
    static constexpr uint8_t kReset = 0x0B;

    constexpr FrameDetector(uint8_t command, uint8_t crcLow, uint8_t crcHigh)
        : frame_{0x7E, 0x01, 0x00, command, crcLow, crcHigh, 0x7E} {}

    constexpr bool feed(uint8_t value) {
        if (value == frame_[matched_]) {
            if (++matched_ < sizeof(frame_)) return false;
            // The closing flag may also open the next frame.
            matched_ = 1;
            return true;
        }
        matched_ = value == frame_[0] ? 1 : 0;
        return false;
    }

  private:
    uint8_t frame_[7];
    size_t matched_ = 0;
};

constexpr FrameDetector makeKnockDetector() {
    return FrameDetector(FrameDetector::kConnect, 0xF1, 0xE1);
}
constexpr FrameDetector makeResetDetector() {
    return FrameDetector(FrameDetector::kReset, 0xAB, 0x4E);
}

// Turns the board into a USB-to-panel serial cable so the panel's own firmware
// updater can be used through it, at whatever baud rate and format the PC
// program selects. Everything else is stopped first. Only a reset or power loss
// ends it.
class UsbPassthrough {
  public:
    // True while a PC is using the USB port. Always false on power alone.
    static bool hostConnected();
    // True once a PC program wants the panel: an updater has knocked, or data
    // has arrived at a baud rate other than 115200.
    bool requested();
    void begin();
    // Returns true while data is moving, so the caller can skip its pause.
    bool loop();

  private:
    struct LineSettings {
        uint32_t baud;
        uint32_t config;
    };

    FrameDetector knock_ = makeKnockDetector();
    FrameDetector reset_ = makeResetDetector();
    LineSettings line_{};
    bool txAttached_ = false;
    // An updater has knocked and has not finished: TX must stay attached.
    bool updaterSession_ = false;
    // The panel has sent something since the updater first knocked.
    bool panelAnswered_ = false;
    // The updater told the panel to restart; release TX without delay.
    bool resetSent_ = false;
    bool hostPortOpen_ = false;
    uint32_t lastHostByteAt_ = 0;
    uint8_t toHost_[512];
    size_t toHostCount_ = 0;
    size_t toHostSent_ = 0;

    static bool readHostLine(LineSettings& line);
    void followHostLine();
    void startUart();
    bool pumpHostToPanel();
    bool pumpPanelToHost();
    void attachTx();
    void releaseTx();
    void trackHostPort();
    bool txReleaseDue() const;
};
