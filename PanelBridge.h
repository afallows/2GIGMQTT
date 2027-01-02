#pragma once

#include <Arduino.h>
#include <WiFi.h>

#include <atomic>
#include <deque>

#include "AppConfig.h"
#include "CredentialStore.h"
#include "Gc2ConsoleParser.h"
#include "ZoneMemory.h"
#include "ZwaveService.h"

class PanelBridge {
  public:
    enum class AlarmCommand { ArmHome, ArmAway, Disarm };

    PanelBridge(CredentialStore& credentials, Gc2ConsoleParser& parser,
                Gc2State& state, ZoneMemory& zoneMemory);

    void begin();
    void loop();
    void setNetworkReady(bool ready);
    void stopNetwork();
    // Hand the panel UART to USB passthrough. Only a restart takes it back.
    void releaseForPassthrough();
    // Ends all Z-Wave activity. Before passthrough this comes ahead of the
    // MQTT disconnect, so that the outcome can still be published.
    void stopZwave() { zwave_.setLink(ZwaveLink::Off, millis()); }
    ZwaveService& zwave() { return zwave_; }
    // True after /passthrough is entered on the Telnet console.
    bool passthroughRequested() const { return passthroughRequested_; }
    void requestAutoBaud();
    // Apply the saved listen-only choice. Until this is called for a
    // provisioned bridge, nothing is ever transmitted to the panel.
    void setListenOnly(bool enabled);
    bool listenOnly() const { return listenOnly_; }
    bool setBaudOverride(uint32_t baud);
    String baudState() const;
    bool requestAlarmCommand(AlarmCommand command);
    bool requestZoneBypass(uint8_t zone, bool bypassed);
    bool requestZoneChime(uint8_t zone, uint8_t mode);
    bool requestSounderVolume(uint8_t percent);
    String debugUnlockState() const;
    // UART driver overflow / buffer-full events since boot. Any non-zero
    // value means panel bytes were lost.
    uint32_t uartErrorCount() const { return uartErrorCount_; }
    const String& alarmCommandAction() const { return alarmCommandAction_; }
    const String& alarmCommandStatus() const { return alarmCommandStatus_; }
    const String& alarmCommandDetail() const { return alarmCommandDetail_; }
    uint32_t alarmCommandRevision() const { return alarmCommandRevision_; }

  private:
    enum class BaudState { Waiting, RetryDelay, Validating, Ready };
    enum class TxMode { Passive, Monitor, Maintenance };
    enum class UnlockPhase {
        NotStarted,
        SendCalibration,
        WaitCalibration,
        SendBuildInfo,
        WaitBuildInfo,
        SendRtc,
        WaitRtc,
        SendHomeId,
        WaitHomeId,
        EvaluateIdentity,
        SendUnlock,
        WaitUnlock,
        SendVerification,
        WaitVerification,
        Complete,
        Failed
    };
    enum class TelnetParseState { Data, Iac, Option, Subnegotiation, SubIac };
    enum class ClientAuthState { Disconnected, AwaitingPassword, Authenticated };
    enum class AlarmControlPhase {
        Idle,
        Unlocking,
        SendCommand,
        WaitCommand
    };

    CredentialStore& credentials_;
    Gc2ConsoleParser& parser_;
    Gc2State& state_;
    ZoneMemory& zoneMemory_;
    HardwareSerial& panel_;
    WiFiServer server_;
    WiFiClient client_;

    bool networkReady_ = false;
    bool passthroughRequested_ = false;
    bool serverStarted_ = false;
    uint32_t bootTime_ = 0;
    uint32_t currentBaud_ = 0;
    BaudState baudState_ = BaudState::Waiting;
    uint32_t baudStateStartedAt_ = 0;
    static constexpr uint8_t kMaxBaudCandidates = 11;
    uint32_t baudCandidates_[kMaxBaudCandidates]{};
    uint8_t baudCandidateCount_ = 0;
    uint8_t baudCandidateIndex_ = 0;
    uint32_t trialBaud_ = 0;
    size_t validationByteCount_ = 0;
    size_t validationPrintableCount_ = 0;
    String validationLine_;

    UnlockPhase unlockPhase_ = UnlockPhase::NotStarted;
    uint32_t nextUnlockActionAt_ = 0;
    uint32_t lastPanelCommandAt_ = 0;
    uint32_t lastPanelRxAt_ = 0;
    uint32_t pollBackoffUntil_ = 0;
    uint8_t identityAttempts_ = 0;
    uint8_t unlockAttempts_ = 0;
    uint8_t unlockVerificationAttempts_ = 0;
    uint32_t nextUnlockSupervisionAt_ = 0;
    uint32_t panelSerialNumber_ = 0;
    uint32_t zwaveHomeId_ = 0;  // Unlock fallback for GC2 V1.5 only.
    bool homeIdRequested_ = false;
    uint8_t panelMonth_ = 0;
    uint8_t panelDay_ = 0;
    uint16_t panelYear_ = 0;
    int debugLockState_ = -1;

    String panelLine_;
    String telnetLine_;
    std::deque<String> commandQueue_;
    TelnetParseState telnetParseState_ = TelnetParseState::Data;
    ClientAuthState clientAuthState_ = ClientAuthState::Disconnected;
    uint8_t failedPasswordAttempts_ = 0;
    bool suppressByteAfterCr_ = false;
    // Monitor mode permits supervised unlock, allow-listed MQTT control, and
    // zone polling. Every command attaches TX only for its transmitted bytes.
    TxMode txMode_ = TxMode::Passive;
    // Hard interlock checked where the TX pin is attached, independent of
    // txMode_. True until setup has been completed with controls allowed.
    bool listenOnly_ = true;
    uint32_t nextZoneMetadataPollAt_ = 0;
    uint32_t nextZoneStatePollAt_ = 0;
    uint32_t nextZoneTroublePollAt_ = 0;
    uint32_t nextSounderStatusPollAt_ = 0;
    uint32_t nextPanelStatusPollAt_ = 0;
    uint32_t nextAlarmMemoryPollAt_ = 0;
    // The panel has announced a change, so these are wanted now.
    bool troubleMemoryChanged_ = false;
    bool alarmMemoryChanged_ = false;
    uint32_t lastPollAt_ = 0;
    struct ProtectedCommand {
        String action;
        String command;
    };
    std::deque<ProtectedCommand> protectedQueue_;
    AlarmControlPhase alarmControlPhase_ = AlarmControlPhase::Idle;
    String alarmCommandText_;
    String alarmCommandAction_ = "none";
    String alarmCommandStatus_ = "idle";
    String alarmCommandDetail_;
    uint32_t alarmCommandRevision_ = 1;
    uint32_t nextAlarmControlActionAt_ = 0;
    uint32_t alarmControlStartedAt_ = 0;
    bool alarmCommandTransmitted_ = false;
    ZwaveService zwave_;
    uint32_t zwaveReadSentAt_ = 0;
    uint32_t clientConnectedAt_ = 0;
    uint32_t clientBlockedSince_ = 0;
    uint32_t clientDroppedBytes_ = 0;
    uint8_t telnetTx_[AppConfig::kTelnetTxBufferSize];
    size_t telnetTxHead_ = 0;  // Next byte to send.
    size_t telnetTxCount_ = 0;
    uint32_t telnetTxQueuedAt_ = 0;
    // Written by the UART event task, read by the main loop.
    std::atomic<uint32_t> uartErrorCount_{0};
    std::atomic<uint32_t> uartOverflowCount_{0};
    std::atomic<uint32_t> uartFrameErrorCount_{0};
    uint32_t panelByteCount_ = 0;
    uint32_t panelNonTextByteCount_ = 0;
    uint32_t telnetDroppedTotal_ = 0;

    void processBaudDetection();
    static bool validBaud(uint32_t baud);
    void addBaudCandidate(uint32_t baud);
    void startBaudValidation();
    void startCurrentBaudCandidate();
    void processBaudValidation();
    void rejectCurrentBaudCandidate(const char* reason);
    void acceptCurrentBaudCandidate(const String& evidence);
    static bool plausiblePanelText(const String& line);
    void restartBaudDetection();
    void startPanelUart(uint32_t baud);

    void installUartErrorCounters();
    void sendStatusReport();
    void sendZoneReport();
    void processPanelInput();
    void processPanelByte(uint8_t value);
    void inspectPanelLine(const String& line);
    void inspectPanelText(const String& text, bool mayUnlock);
    void processUnlock();
    void processUnlockSupervisor();
    void processAlarmControl();
    bool beginProtectedCommand(const String& action, const String& command);
    bool startProtectedCommand(const String& action, const String& command);
    void setAlarmCommandStatus(const String& status, const String& detail);
    void finishAlarmControl();
    void abortAlarmControl(const String& reason);
    bool attachPanelTx();
    void releasePanelTx();
    bool sendPanelCommand(const String& command);
    bool sendBridgeCommand(const String& command);
    bool sendMonitorCommand(const char* command);
    void processMonitorPolling();
    void processZwave();
    bool monitorPollDue() const;
    bool monitorPollLate() const;
    static uint32_t calculateUnlockCode(uint32_t serialNumber, uint8_t day,
                                        uint8_t month, uint16_t year);

    void processServer();
    void acceptClient();
    void disconnectClient();
    void processTelnetInput();
    void processTelnetByte(uint8_t value);
    void processTelnetData(uint8_t value);
    void finishTelnetLine();
    void processManualCommandQueue();
    bool processLocalCommand(const String& command);
    void scheduleAutomaticUnlock();
    void enterPassiveMode(const char* reason);
    void enterMonitorMode();
    void configureClientSocket();
    bool clientWrite(const uint8_t* data, size_t length);
    void flushClient(bool force);
    bool clientPrint(const String& text);
    void writePanelDataToClient(const uint8_t* data, size_t length);
    void sendClientStatus(const String& message);
    void sendConnectionBanner();

    bool userInputAllowed() const;
    bool panelReady() const { return baudState_ == BaudState::Ready; }
    static bool deadlineReached(uint32_t deadline);
};
