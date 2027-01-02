// Host test of the real PanelBridge and MqttService around the Z-Wave service:
// whose turn it is on the panel's console, and that alarm control, the debug
// unlock and the zone polls work as before. host/ stands in for Arduino.
// All devices are made up.

#include <functional>
#include <memory>

#include "DeviceIdentity.h"
#include "MqttService.h"
#include "PanelBridge.h"
#include "sim_panel.h"

uint32_t hostMillis = 1000;
HardwareSerial Serial;
HardwareSerial Serial1;
HostSocket hostSocket;
HostBroker hostBroker;
std::map<std::string, std::string> hostFlash;
int hostFlashWrites = 0;

static int failures = 0;
static int checks = 0;

#define CHECK(condition)                                                    \
    do {                                                                    \
        ++checks;                                                           \
        if (!(condition)) {                                                 \
            ++failures;                                                     \
            printf("  FAILED %s:%d: %s\n", __func__, __LINE__, #condition); \
        }                                                                   \
    } while (false)

// ---- The parts of the sketch that need real hardware ----

static bool savedListenOnly = false;
bool CredentialStore::hasTelnetPassword() const { return true; }
bool CredentialStore::verifyTelnetPassword(const String& password) const {
    return password == "password";
}
bool CredentialStore::ensureOtaPasswordHashForVerifiedPassword(const String&) {
    return true;
}
bool CredentialStore::loadMqttSettings(MqttSettings& settings) const {
    settings.enabled = true;
    settings.host = "broker";
    settings.baseTopic = "base";
    return true;
}
bool CredentialStore::listenOnly() const { return savedListenOnly; }
bool CredentialStore::setListenOnly(bool enabled) {
    savedListenOnly = enabled;
    return true;
}
namespace DeviceIdentity {
static const String kId("test");
const String& macHex() { return kId; }
const String& mqttDeviceId() { return kId; }
const String& displayName() { return kId; }
const String& legacyMqttDeviceId() { return kId; }
const char* firmwareBuild() { return "now"; }
String firmwareString() { return kId; }
}  // namespace DeviceIdentity

using std::string;

static bool has(const string& text, const string& part) {
    return text.find(part) != string::npos;
}

// ---- The panel's own commands, as far as the bridge needs them ----

struct Rig {
    SimPanel panel;
    CredentialStore credentials;
    Gc2State state;
    Gc2ConsoleParser parser{state};
    ZoneMemory zones{state};
    PanelBridge bridge{credentials, parser, state, zones};
    MqttService mqtt{credentials, state, bridge};
    string typed;
    string lastPanelText;
    bool answersUnlock = true;
    struct Sent {
        uint32_t at;
        string line;
    };
    std::vector<Sent> sent;

    Rig() {
        Serial1.input.clear();
        Serial1.output.clear();
        hostSocket = HostSocket{};
        hostBroker = HostBroker{};
        hostFlash.clear();
        hostFlashWrites = 0;
        savedListenOnly = false;
        panel.startedMs = hostMillis;
        panel.locked = true;
        simDevices(panel);
    }

    void begin() {
        bridge.begin();
        bridge.setListenOnly(savedListenOnly);
        mqtt.begin();
        mqtt.setNetworkReady(true);
        bridge.setNetworkReady(true);
        bridge.setBaudOverride(19200);
    }

    void receive(const string& line) {
        sent.push_back({hostMillis, line});
        const uint32_t at = hostMillis + 20;
        if (line == "cal_values") {
            panel.say(at, "Serial Number 00123456");
        } else if (line == "rtc") {
            panel.say(at, "RTC 01/02/2027 10:00:00");
        } else if (line.rfind("unlock ", 0) == 0) {
            if (answersUnlock) panel.locked = false;
        } else if (line == "panel_misc") {
            panel.say(at, string("debug_lock_state ") +
                              (panel.locked ? "1" : "2"));
        } else if (line == "zones") {
            panel.say(at, "Zone 02  Exit  00123456  0000000D  CLOSED  (RCVR)");
        } else if (panel.locked && (line.rfind("arm_", 0) == 0 ||
                                    line.rfind("disarm", 0) == 0)) {
            panel.say(at, line + " is not available when debug is locked");
        } else {
            panel.receive(line, hostMillis);
        }
    }

    void step() {
        hostMillis += 5;
        while (!panel.output.empty() &&
               static_cast<int32_t>(hostMillis - panel.output.front().at) >=
                   0) {
            for (const char value : panel.output.front().line + "\r\n") {
                Serial1.input.push_back(static_cast<uint8_t>(value));
            }
            panel.output.pop_front();
        }
        bridge.loop();
        mqtt.loop();
        for (const char value : Serial1.output) {
            if (value != '\r') {
                typed += value;
                continue;
            }
            if (!typed.empty()) receive(typed);
            typed.clear();
        }
        Serial1.output.clear();
    }
    void run(uint32_t ms) {
        const uint32_t until = hostMillis + ms;
        while (static_cast<int32_t>(hostMillis - until) < 0) step();
    }
    bool runUntil(const std::function<bool()>& done, uint32_t limit) {
        const uint32_t until = hostMillis + limit;
        while (!done() && static_cast<int32_t>(hostMillis - until) < 0) step();
        return done();
    }
    void start() {
        begin();
        CHECK(runUntil([this] { return bridge.zwave().available(); }, 180000));
        run(20000);
    }
    void message(const string& topic, const string& payload) {
        const string full = "base/test/" + topic;
        if (hostBroker.subscriptions.count(full) != 0) {
            hostBroker.toBridge.push_back({full, payload, false});
        }
    }
    void light(int index, const char* value = "true") {
        message("zwave/set",
                "{\"node\":5,\"property\":\"on\",\"value\":" + string(value) +
                    ",\"request_id\":\"Light-" + std::to_string(index) + "\"}");
    }
    Sent at(size_t index) const {
        return index < sent.size() ? sent[index] : Sent{0, "nothing"};
    }
    string topic(const string& name) const {
        const auto found = hostBroker.retained.find("base/test/" + name);
        return found == hostBroker.retained.end() ? "" : found->second;
    }
    int count(const string& start, size_t from = 0) const {
        int total = 0;
        for (size_t index = from; index < sent.size(); ++index) {
            if (sent[index].line.rfind(start, 0) == 0) ++total;
        }
        return total;
    }
    uint32_t sentAt(const string& start, size_t from = 0) const {
        for (size_t index = from; index < sent.size(); ++index) {
            if (sent[index].line.rfind(start, 0) == 0) return sent[index].at;
        }
        return 0;
    }
    uint32_t longestGap(const string& start, size_t from) const {
        uint32_t last = sent[from].at;
        uint32_t longest = 0;
        for (size_t index = from; index < sent.size(); ++index) {
            if (sent[index].line.rfind(start, 0) != 0) continue;
            longest = max(longest, sent[index].at - last);
            last = sent[index].at;
        }
        return max(longest, hostMillis - last);
    }
    string statuses() const {
        string found;
        for (const HostBroker::Message& entry : hostBroker.log) {
            if (entry.topic != "base/test/zwave/command_status") continue;
            for (const char* word : {"sent", "accepted", "done", "failed",
                                     "no_answer", "expired"}) {
                if (has(entry.payload, string("\"") + word + "\"")) {
                    found += string(word) + " ";
                }
            }
        }
        return found;
    }
};

static void testStart() {
    Rig rig;
    hostBroker.retained["base/test/zwave/set"] =
        "{\"node\":9,\"property\":\"lock\",\"value\":\"unlocked\"}";
    rig.start();
    // The retained unlock was cleared before it could be read.
    CHECK(rig.topic("zwave/set").empty() && rig.count("zwb_set") == 0);
    for (const string& topic : hostBroker.subscriptions) {
        CHECK(!has(topic, "#") && !has(topic, "+"));
    }
    CHECK(has(rig.topic("zwave/status"), "\"nodes\":[5,6,9,14,20,30]"));
    CHECK(hostFlash.count("gc2zwave/nodes") == 1);
    const int writes = hostFlashWrites;
    // Nothing goes out before the unlock, and the polls take turns.
    CHECK(rig.sentAt("zwb_hello") > rig.sentAt("unlock "));
    CHECK(rig.sentAt("zone_info 1") < rig.sentAt("zwb_push"));
    const size_t hellos = static_cast<size_t>(rig.count("zwb_hello"));
    rig.run(3700000);
    CHECK(rig.count("zwb_hello") == static_cast<int>(hellos) && hellos == 1);
    CHECK(rig.count("unlock ") == 1 && rig.count("panel_misc") >= 12);
    CHECK(rig.longestGap("zones", 10) < 45000);
    CHECK(hostFlashWrites == writes);
}

static void testStock() {
    Rig rig;
    rig.panel.stock = true;
    rig.begin();
    rig.run(3700000);
    CHECK(rig.count("zwb_") == 3 && rig.count("zwb_hello") == 3);
    CHECK(rig.count("panel_misc") >= 12 && rig.count("unlock ") == 1);
    CHECK(has(rig.topic("zwave/status"), "\"supported\":false"));
    CHECK(rig.longestGap("zones", 12) < 45000);
    CHECK(hostFlash.count("gc2zwave/nodes") == 0);
    for (const auto& entry : hostBroker.retained) {
        CHECK(!has(entry.first, "zwave/") ||
              entry.first == "base/test/zwave/status");
    }
}

// Every line has to go to the record parser first.
static void testUnlockText() {
    Rig rig;
    rig.answersUnlock = false;
    rig.begin();
    const uint32_t received = rig.state.receivedLineCount();
    CHECK(rig.runUntil([&rig] { return rig.count("unlock ") == 1; }, 60000));
    // Good, damaged, and a zwb_set that the console echoes.
    const string lines[] = {
        simRecord("t=st n=9 c=0 p=lock val=unlocked src=rep"),
        "ZWB1 t=st n=9 c=0 p=lock val=unlocked src=rep *0000",
        "zwb_set 7 9 0 lock unlocked 99 *1234"};
    for (int index = 0; index < 400; ++index) {
        rig.panel.say(hostMillis, lines[index % 3]);
        rig.run(50);
        CHECK(rig.bridge.debugUnlockState() != "unlocked");
    }
    CHECK(rig.state.receivedLineCount() - received >= 400);
    CHECK(rig.count("zwb_") == 0);
}

static void testAlarmFirst() {
    Rig rig;
    rig.start();
    // A queue full of lights, and then a disarm.
    size_t before = rig.sent.size();
    for (int index = 0; index < 20; ++index) {
        rig.light(index, index % 2 == 0 ? "true" : "false");
    }
    rig.run(5000);
    CHECK(rig.count("zwb_set", before) >= 4);
    for (int round = 0; round < 3; ++round) {
        before = rig.sent.size();
        const uint32_t asked = hostMillis;
        rig.message("panel/set", "DISARM");
        rig.run(3000);
        // At most the one that was on the line already.
        CHECK(rig.at(before).line == "disarm 0");
        CHECK(rig.at(before).at - asked < 1400);
    }
    // Several alarm commands: none of ours in between.
    before = rig.sent.size();
    rig.message("panel/set", "ARM_AWAY");
    rig.message("panel/bypass/set", "{\"zone\":2,\"bypassed\":true}");
    rig.message("panel/set", "DISARM");
    rig.run(9000);
    CHECK(rig.at(before).line == "arm_flags 0 A00" &&
          rig.at(before + 1).line == "bypass 2" &&
          rig.at(before + 2).line == "disarm 0");
    rig.run(30000);
    CHECK(rig.count("zwb_set") == 20);
    const string statuses = rig.statuses();
    size_t done = 0;
    for (size_t at = 0; (at = statuses.find("done", at)) != string::npos; ++at) {
        ++done;
    }
    CHECK(done == 20);
    CHECK(has(rig.topic("zwave/command_status"), "\"Light-19\""));
    for (size_t index = 1; index < rig.sent.size(); ++index) {
        CHECK(rig.sent[index].at - rig.sent[index - 1].at >= 1000);
    }
}

static void testAlarmInList() {
    Rig rig;
    rig.panel.pageLength = 1000;
    rig.start();
    for (int delay = 0; delay < 3000; delay += 450) {
        rig.message("uart/baud/set", "115200");
        rig.run(100);
        rig.message("uart/baud/set", "19200");
        size_t before = rig.sent.size();
        CHECK(rig.runUntil(
            [&rig, before] { return rig.count("zwb_list", before) == 1; },
            120000));
        rig.run(static_cast<uint32_t>(delay));
        before = rig.sent.size();
        const uint32_t asked = hostMillis;
        rig.message("panel/set", "DISARM");
        CHECK(rig.runUntil(
            [&rig, before] { return rig.sent.size() > before; }, 5000));
        CHECK(rig.at(before).line == "disarm 0" &&
              rig.at(before).at - asked < 2000);
        CHECK(rig.runUntil([&rig] { return rig.bridge.zwave().available(); },
                           60000));
    }
}

static void testPollsUnderLoad() {
    Rig rig;
    rig.panel.pageLength = 1;  // A page for each device.
    rig.start();
    const size_t before = rig.sent.size();
    // Someone drags a slider for five minutes.
    for (int index = 0; index < 600; ++index) {
        rig.light(index, index % 2 == 0 ? "true" : "false");
        rig.run(500);
    }
    CHECK(rig.longestGap("zones", before) < 80000);
    rig.run(40000);
}

static void testRelock() {
    Rig rig;
    rig.start();
    size_t before = rig.sent.size();
    // The panel restarts without a word and refuses the next command.
    rig.panel.restart(hostMillis);
    rig.panel.locked = true;
    rig.light(1);
    rig.run(3000);
    CHECK(rig.statuses() == "sent no_answer ");
    CHECK(has(rig.topic("zwave/status"), "\"available\":false"));
    CHECK(rig.runUntil([&rig] { return rig.bridge.zwave().available(); },
                       120000));
    CHECK(rig.count("unlock ", before) == 1 &&
          rig.count("zwb_hello", before) == 1 &&
          rig.count("zwb_push 1", before) == 1);

    // Locked at a disarm: the same unlock as ever, and nothing in between.
    rig.panel.locked = true;
    before = rig.sent.size();
    rig.panel.say(hostMillis, "debug is now locked");
    rig.run(100);
    rig.light(2);
    rig.message("panel/set", "DISARM");
    CHECK(rig.runUntil([&rig, before] { return rig.count("disarm", before) > 0; },
                       60000));
    CHECK(rig.count("zwb_", before) == 0);
    CHECK(!rig.panel.locked);
}

static void telnet(Rig& rig, const string& line) {
    for (const char value : line + "\r") {
        hostSocket.input.push_back(static_cast<uint8_t>(value));
    }
    rig.run(50);
}

static void testTelnet() {
    Rig rig;
    rig.start();
    hostSocket.open = true;
    rig.run(50);
    telnet(rig, "password");
    hostSocket.output.clear();
    telnet(rig, "/status");
    CHECK(has(hostSocket.output,
              "Z-Wave:         supported, 6 devices, 0 damaged records"));

    // Typed commands go before ours.
    telnet(rig, "/listen off");
    rig.run(10000);  // The unlock is checked first.
    size_t before = rig.sent.size();
    for (int index = 0; index < 5; ++index) rig.light(index);
    rig.run(1500);
    telnet(rig, "help");
    telnet(rig, "help");
    const size_t typed = rig.sent.size();
    rig.run(2500);
    CHECK(rig.at(typed).line == "help" && rig.at(typed + 1).line == "help");
    rig.run(10000);
    CHECK(rig.count("zwb_set", before) == 5);

    // Listen-only until the restart, and saved.
    for (const char* command : {"/listen on", "/passive on"}) {
        telnet(rig, "/monitor");
        CHECK(rig.runUntil([&rig] { return rig.bridge.zwave().available(); },
                           120000));
        for (int index = 0; index < 5; ++index) rig.light(index);
        rig.run(1200);
        before = rig.sent.size();
        telnet(rig, command);
        rig.run(500);
        CHECK(has(rig.topic("zwave/status"), "\"available\":false"));
        CHECK(has(rig.topic("zwave/command_status"), "\"unavailable\""));
        rig.light(9);
        rig.run(700000);
        CHECK(rig.sent.size() == before);
    }
    telnet(rig, "/passive off");
    CHECK(rig.runUntil([&rig] { return rig.bridge.zwave().available(); },
                       120000));
}

static void testPassthrough() {
    Rig rig;
    rig.start();
    rig.panel.neverAct = true;
    rig.light(1);
    rig.light(2);
    rig.light(3);
    rig.run(1100);
    CHECK(rig.statuses() == "sent accepted ");
    const size_t before = rig.sent.size();
    // As startPassthrough() in the sketch does it.
    rig.bridge.stopZwave();
    rig.mqtt.stopNetwork();
    rig.bridge.releaseForPassthrough();
    CHECK(rig.statuses() == "sent accepted no_answer failed failed ");
    CHECK(has(rig.topic("zwave/status"), "\"available\":false"));
    CHECK(hostBroker.log.back().payload == "offline");
    CHECK(rig.sent.size() == before && !hostBroker.connected);
}

static void testBrokerAway() {
    Rig rig;
    rig.start();
    rig.light(1);
    rig.run(100);
    hostBroker.connected = hostBroker.up = false;
    rig.run(20000);
    hostBroker.retained.clear();
    hostBroker.up = true;
    rig.run(30000);
    CHECK(has(rig.topic("zwave/status"), "\"nodes\":[5,6,9,14,20,30]"));
    CHECK(has(rig.topic("zwave/005/state"), "true"));
    CHECK(has(rig.topic("zwave/command_status"),
              "\"request_id\":\"Light-1\"") &&
          has(rig.topic("zwave/command_status"), "\"done\""));
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const struct {
        const char* name;
        void (*run)();
    } tests[] = {
        {"start", testStart}, {"stock panel", testStock},
        {"unlock text", testUnlockText}, {"alarm first", testAlarmFirst},
        {"alarm in list", testAlarmInList},
        {"polls under load", testPollsUnderLoad}, {"re-lock", testRelock},
        {"telnet", testTelnet}, {"passthrough", testPassthrough},
        {"broker away", testBrokerAway},
    };
    for (const auto& test : tests) {
        const int before = failures;
        test.run();
        printf("%s %s\n", failures == before ? "ok    " : "FAILED", test.name);
    }
    printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
