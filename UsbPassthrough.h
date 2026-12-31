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

// Recognizes the GC2 updater's CONNECT frame ("knock") in the USB stream. The
// updater repeats it about every 30 ms while the panel is power-cycled, so
// missing the first few is harmless.
class KnockDetector {
  public:
    constexpr bool feed(uint8_t value) {
        if (value == kKnock[matched_]) {
            if (++matched_ < sizeof(kKnock)) return false;
            // The closing flag may also open the next frame.
            matched_ = 1;
            return true;
        }
        matched_ = value == kKnock[0] ? 1 : 0;
        return false;
    }

  private:
    static constexpr uint8_t kKnock[] = {0x7E, 0x01, 0x00, 0x01,
                                         0xF1, 0xE1, 0x7E};
    size_t matched_ = 0;
};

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

    KnockDetector knock_;
    LineSettings line_{};
    bool txAttached_ = false;
    // An updater has knocked at the current baud rate.
    bool updaterSession_ = false;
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
};
