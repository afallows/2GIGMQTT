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

// Another line that lost its line end may not be lost with the record.
static void testGluedText() {
    Rig rig;
    rig.start();
    const string good = simRecord("t=st n=5 c=0 p=on val=1 src=rep");
    const string prefix = "[0:04:25.15]                 zwb:  ";
    const string live = "[0:04:25.16] sensors_handle_345MHz_sensor:  Zone 2 ";
    const auto say = [&rig](const string& line) {
        rig.panel.say(hostMillis, line);
        rig.run(50);
    };
    const auto open = [&rig] { return rig.state.zone(2).open; };
    const uint32_t unknown = rig.state.unknownLineCount();
    const uint32_t received = rig.state.receivedLineCount();
    say(good);
    say(prefix + good);
    CHECK(rig.state.unknownLineCount() == unknown);
    CHECK(rig.state.receivedLineCount() == received + 2);

    say(good + "Zone 02  Exit  00123456  0000000D  OPEN  (RCVR)");
    CHECK(open());
    say(live + "RESTORED  " + good);
    CHECK(!open());
    say(good + live + "OPENED  " + good);
    CHECK(open());
    say(good + "  02  Exit/Entry #1   0    0   00123456  0000010D");
    CHECK(!open());
    // Inside a damaged one.
    say("ZWB1 t=st n=5 c=0 p=on" + live + "OPENED val=1 src=rep *9D95");
    CHECK(open());
    say("ZWB1 t=dev n=5 k=swiZone 02  Exit  00123456  0000000D  CLOSED  (RCVR)");
    CHECK(!open());
    say("ZWB1 t=st n=5 c=0" + good + live + "OPENED");
    CHECK(open());
    CHECK(rig.state.unknownLineCount() == unknown);

    size_t before = rig.sent.size();
    say("ZWB1 t=st n=5 c=0 ALARM_MEMORY_UPDATED val=1 *9D95");
    rig.run(12000);  // Another poll may be due before it.
    CHECK(rig.count("alarm_memory", before) == 1);

    // The lock message, good record or not, starts the unlock over.
    for (const string& record :
         {good, string("ZWB1 t=st n=5 c=0 p=on val=1 src=rep *0000")}) {
        CHECK(rig.runUntil([&rig] { return rig.bridge.zwave().available(); },
                           120000));
        before = rig.sent.size();
        rig.panel.locked = true;
        say(record + "debug is now locked");
        CHECK(rig.runUntil(
            [&rig, before] { return rig.count("unlock ", before) == 1; },
            60000));
    }
}

static void testGluedUnlock() {
    for (const bool damaged : {true, false}) {
        Rig rig;
        rig.answersUnlock = false;
        rig.begin();
        CHECK(rig.runUntil([&rig] { return rig.count("unlock ") == 1; },
                           60000));
        const string record = simRecord("t=st n=5 c=0 p=on val=1 src=rep");
        const std::vector<string> lines =
            damaged ? std::vector<string>{
                          "ZWB1 t=st n=5 c=0 debug is unlocked",
                          "ZWB1 t=st n=5 c=0 debug_lock_state 2",
                          "ZWB1 t=st" + record + "debug is unlocked",
                          // Its marker is gone.
                          "B1 t=st n=9 c=0 p=lock val=unlocked src=rep *D01C"}
                    : std::vector<string>{record + "debug is unlocked"};
        bool unlocked = false;
        for (size_t index = 0; index < 400; ++index) {
            rig.panel.say(hostMillis, lines[index % lines.size()]);
            rig.run(50);
            unlocked |= rig.bridge.debugUnlockState() == "unlocked";
        }
        CHECK(unlocked != damaged);
    }
}

// The answer to the regular lock check lands inside a record and loses its
// line end, so the record's next digits stick to the lock state.
static void testSplitLockAnswer() {
    const string record = simRecord("t=st n=5 c=0 p=on val=1 src=rep");
    // Behind the marker: without it the line is no record.
    for (size_t at = 4; at <= record.size(); ++at) {
        hostMillis = 1000;
        Rig rig;
        rig.start();
        const size_t before = rig.sent.size();
        rig.panel.output.clear();
        rig.runUntil([&] { return rig.count("panel_misc", before) == 1; },
                     400000);
        for (auto& output : rig.panel.output) {
            if (has(output.line, "debug_lock_state")) {
                output.line = record.substr(0, at) + "debug_lock_state 2" +
                              record.substr(at);
            }
        }
        rig.run(100);
        rig.message("panel/set", "DISARM");
        rig.runUntil([&] { return rig.count("disarm", before) > 0; }, 30000);
        CHECK(rig.count("disarm", before) == 1);
    }
}

// After a restart the old retained states look current as soon as the bridge is
// online, unless the status says otherwise first.
static void testRestartStatus() {
    std::map<string, string> retained;
    std::map<string, string> flash;
    {
        Rig rig;
        rig.start();
        retained = hostBroker.retained;
        flash = hostFlash;
    }
    for (const bool known : {true, false}) {
        Rig rig;
        rig.panel.stock = !known;
        if (known) {
            hostBroker.retained = retained;
            hostFlash = flash;
        }
        rig.begin();
        rig.run(20000);
        size_t status = 0;
        size_t online = 0;
        for (size_t index = hostBroker.log.size(); index-- > 0;) {
            const HostBroker::Message& entry = hostBroker.log[index];
            if (entry.topic == "base/test/zwave/status") {
                CHECK(has(entry.payload, "\"available\":false") &&
                      entry.retained);
                CHECK(has(entry.payload, known ? "[5,6,9,14,20,30]" : "[]"));
                status = index;
            } else if (has(entry.topic, "/zwave/")) {
                CHECK(entry.topic == "base/test/zwave/set" ||
                      entry.topic == "base/test/zwave/ping");
            }
            if (entry.payload == "online") online = index;
        }
        CHECK(status < online);
        CHECK(has(rig.topic("manifest"), "\"zwave\":true"));
    }
    // A short break of the connection alone is no reason.
    Rig rig;
    rig.start();
    const size_t before = hostBroker.log.size();
    hostBroker.connected = false;
    rig.run(20000);
    for (size_t index = before; index < hostBroker.log.size(); ++index) {
        CHECK(!has(hostBroker.log[index].payload, "\"available\":false"));
    }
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
    // Someone drags a slider for half an hour, and doors are locked meanwhile.
    for (int index = 0; index < 3600; ++index) {
        rig.light(index, index % 2 == 0 ? "true" : "false");
        if (index % 37 == 0) {
            rig.message("zwave/set",
                        "{\"node\":9,\"property\":\"lock\",\"value\":"
                        "\"locked\",\"request_id\":\"Door\"}");
        }
        if (index % 500 == 250) {
            const size_t from = rig.sent.size();
            const char* poll = index % 1000 == 250 ? "alarm_memory"
                                                   : "trouble_memory";
            rig.panel.say(hostMillis, index % 1000 == 250
                                          ? "ALARM_MEMORY_UPDATED"
                                          : "TROUBLE_MEMORY_UPDATED");
            CHECK(rig.runUntil(
                [&rig, poll, from] { return rig.count(poll, from) == 1; },
                20000));
        }
        rig.run(500);
    }
    const struct {
        const char* poll;
        uint32_t longest;  // Twice the interval, or a minute more.
    } polls[] = {{"zones", 60000}, {"trouble_memory", 60000},
                 {"panel_status", 120000}, {"sounder_status", 360000},
                 {"alarm_memory", 360000}};
    for (const auto& entry : polls) {
        CHECK(rig.longestGap(entry.poll, before) < entry.longest + 30000);
    }
    int doors = 0;
    for (const HostBroker::Message& entry : hostBroker.log) {
        if (!has(entry.payload, "\"Door\"")) continue;
        CHECK(!has(entry.payload, "failed"));
        doors += has(entry.payload, "\"done\"");
    }
    // A late poll right after the five-minute check of the debug unlock can
    // take longer than a lock command lives.
    CHECK(doors >= 95);

    // Without that load a scene goes out at once.
    rig.run(120000);
    for (int round = 0; round < 4; ++round) {
        const size_t from = rig.sent.size();
        const uint32_t asked = hostMillis;
        for (int index = 0; index < 20; ++index) rig.light(index);
        CHECK(rig.runUntil(
            [&rig, from] { return rig.count("zwb_set", from) == 20; }, 60000));
        CHECK(hostMillis - asked < 35000);
        rig.run(37000);
    }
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

static void testPing(bool panelPing) {
    Rig rig;
    rig.panel.ping = panelPing;
    const string line = panelPing ? "zwb_set" : "zwb_poll";
    hostBroker.retained["base/test/zwave/ping"] = "{\"node\":5}";
    rig.start();
    CHECK(rig.topic("zwave/ping").empty() && rig.count(line) == 0);
    const auto pingAll = [&rig] {
        for (const int node : {5, 6, 7, 9, 14, 20, 30}) {
            rig.message("zwave/ping",
                        "{\"node\":" + std::to_string(node) + "}");
        }
    };
    size_t before = rig.sent.size();
    rig.message("zwave/ping", "{\"node\":5,\"request_id\":\"Ping-1\"}");
    rig.run(60000);
    CHECK(rig.topic("zwave/ping_status") ==
          string("{\"request_id\":\"Ping-1\",\"node\":5,\"status\":\"") +
              (panelPing ? "answered" : "unknown") + "\",\"reason\":\"\"}");
    CHECK(rig.statuses().empty());
    CHECK(rig.count("zwb_poll 5", before) == 1 &&
          rig.count("zwb_get 5", before) == (panelPing ? 0 : 1));
    if (!panelPing) {
        const uint32_t gap =
            rig.sentAt("zwb_get 5", before) - rig.sentAt("zwb_poll 5", before);
        CHECK(gap >= 5000 && gap < 20000);
    }

    // A flood for a quarter of an hour: the polls and the list keep their
    // turns, and alarm and lock commands don't wait.
    before = rig.sent.size();
    for (int second = 0; second < 900; ++second) {
        pingAll();
        if (second % 100 == 50) {
            const size_t next = rig.sent.size();
            const uint32_t asked = hostMillis;
            rig.message("panel/set", "DISARM");
            rig.message("zwave/set",
                        "{\"node\":9,\"property\":\"lock\",\"value\":"
                        "\"locked\"}");
            rig.run(3000);
            CHECK(rig.at(next).line == "disarm 0" &&
                  rig.at(next).at - asked < 1400);
            CHECK(has(rig.at(next + 1).line, " 9 0 lock locked "));
        }
        rig.run(1000);
    }
    if (panelPing) CHECK(rig.panel.pinged.size() > 100);
    CHECK(rig.longestGap("zones", before) < 60000);
    CHECK(rig.longestGap("trouble_memory", before) < 60000);
    CHECK(rig.longestGap("panel_status", before) < 90000);
    CHECK(rig.count("zwb_list 1", before) >= 1);
    for (const int node : {5, 6, 9, 14, 20, 30}) {
        CHECK(rig.count("zwb_poll " + std::to_string(node), before) > 3);
    }
    CHECK(rig.count("zwb_poll 7") == 0);
    CHECK(rig.bridge.zwave().available());

    // In the middle of several alarm commands.
    rig.run(120000);
    before = rig.sent.size();
    rig.message("panel/set", "ARM_AWAY");
    rig.message("panel/bypass/set", "{\"zone\":2,\"bypassed\":true}");
    pingAll();
    rig.message("panel/set", "DISARM");
    rig.run(9000);
    CHECK(rig.at(before).line == "arm_flags 0 A00" &&
          rig.at(before + 1).line == "bypass 2" &&
          rig.at(before + 2).line == "disarm 0");

    // Passthrough starts while one is under way.
    rig.run(120000);
    rig.panel.devices[6].answersPing = false;
    before = rig.sent.size();
    rig.message("zwave/ping", "{\"node\":6,\"request_id\":\"Ping-2\"}");
    rig.runUntil([&] { return rig.count(line, before) == 1; }, 30000);
    rig.run(1000);
    rig.bridge.stopZwave();
    rig.mqtt.setNetworkReady(false);
    CHECK(rig.topic("zwave/ping_status") ==
          "{\"request_id\":\"Ping-2\",\"node\":6,\"status\":\"failed\","
          "\"reason\":\"unavailable\"}");
}
// The panel reports that its display task is behind, and for a minute the
// bridge only sends what someone asks for. That includes a ping, also when the
// poll that follows the one before is still to come.
static void testPingWhileLagging() {
    for (const bool panelPing : {false, true}) {
        Rig rig;
        rig.panel.ping = panelPing;
        rig.start();
        rig.run(60000);
        const auto isPing = [panelPing](const string& line) {
            return panelPing ? has(line, " ping 1 ") : has(line, "zwb_poll ");
        };
        const auto ping = [&rig](int node, const string& id) {
            rig.message("zwave/ping", "{\"node\":" + std::to_string(node) +
                                          ",\"request_id\":\"" + id + "\"}");
        };
        size_t before = rig.sent.size();
        ping(5, "first");
        CHECK(rig.runUntil(
            [&] {
                return rig.sent.size() > before && isPing(rig.sent.back().line);
            },
            20000));
        for (int index = 0; index < 5; ++index) rig.light(index);
        rig.run(200);
        rig.panel.say(hostMillis, "UI TIMER lag 3");
        rig.run(100);
        const uint32_t lagged = hostMillis;
        before = rig.sent.size();
        for (const int node : {6, 20, 30}) {
            const size_t from = rig.sent.size();
            const string id = "Lag-" + std::to_string(node);
            ping(node, id);
            CHECK(rig.runUntil(
                [&] {
                    for (size_t at = from; at < rig.sent.size(); ++at) {
                        if (isPing(rig.sent[at].line)) return true;
                    }
                    return false;
                },
                10000));
            rig.run(6000);
            const string status = rig.topic("zwave/ping_status");
            CHECK(has(status, id) &&
                  has(status, panelPing ? "answered" : "unknown"));
        }
        // Nothing else went out, and the commands came first.
        rig.run(59000 - (hostMillis - lagged));
        size_t others = 0;
        for (size_t at = before; at < rig.sent.size(); ++at) {
            if (!isPing(rig.sent[at].line)) ++others;
        }
        CHECK(others == static_cast<size_t>(rig.count("zwb_set", before)) -
                            (panelPing ? 3 : 0));
        CHECK(rig.sent.size() - before == others + 3);
        CHECK(rig.count("zwb_poll", before) == (panelPing ? 0 : 3));
        // Then the reads go on.
        before = rig.sent.size();
        rig.run(90000);
        CHECK(rig.count("zones", before) >= 2);
        CHECK(rig.count(panelPing ? "zwb_poll" : "zwb_get", before) >= 3);

        // A panel that stays behind for an hour.
        for (int round = 0; round < 180; ++round) {
            if (round % 2 == 0) rig.panel.say(hostMillis, "UI TIMER lag 3");
            const int node = round % 3 == 0 ? 5 : 6;
            const string id = "Hour-" + std::to_string(round);
            ping(node, id);
            if (round % 7 == 3) rig.light(round);
            rig.run(20000);
            const string status = rig.topic("zwave/ping_status");
            CHECK(has(status, "\"" + id + "\"") && !has(status, "\"sent\"") &&
                  !has(status, "busy"));
        }
    }
}
static void testBridgePing() { testPing(false); }
static void testPanelPing() { testPing(true); }

// The clock reads as negative from 2^31 ms on (24.8 days) and starts again at
// 2^32. A timer that is not refreshed for that long must not stop anything.
static void testLongUptime() {
    for (const bool lagged : {false, true}) {
        hostMillis = 1000;  // The start of the bridge, when timers are 0.
        uint64_t passed = hostMillis;
        Rig rig;
        rig.start();
        if (lagged) {
            rig.panel.say(hostMillis, "UI TIMER lag 3");
            rig.run(90000);
        }
        passed = hostMillis;
        // The days go by in leaps, with a minute of normal work in between.
        const auto run = [&rig, &passed](uint32_t ms) {
            const uint32_t before = hostMillis;
            rig.run(ms);
            passed += hostMillis - before;
        };
        const auto leap = [&passed](uint64_t ms) {
            hostMillis += static_cast<uint32_t>(ms);
            passed += ms;
        };
        const auto set = [&rig](const string& id, const string& command) {
            rig.message("zwave/set",
                        "{" + command + ",\"request_id\":\"" + id + "\"}");
        };
        const auto done = [](const string& id) {
            for (const HostBroker::Message& entry : hostBroker.log) {
                if (has(entry.payload, "\"" + id + "\"") &&
                    has(entry.payload, "\"done\"")) {
                    return true;
                }
            }
            return false;
        };
        for (const uint64_t limit : {1ULL << 31, 1ULL << 32}) {
            const string name = limit == 1ULL << 31 ? "a" : "b";
            constexpr uint64_t kLeap = 3ULL * 86400 * 1000;
            while (passed + kLeap + 200000 < limit) {
                leap(kLeap);
                run(60000);
            }
            leap(limit - 30000 - passed);
            run(28000);
            // One command is under way at the limit itself.
            set(name + "-light",
                "\"node\":5,\"property\":\"on\",\"value\":true");
            run(12000);
            CHECK(passed > limit);
            CHECK(hostMillis == static_cast<uint32_t>(passed));
            CHECK(done(name + "-light"));

            // Seven hours on, everything is due, and timers from the start of
            // the bridge are older than half the clock.
            leap(7 * 3600 * 1000);
            const size_t from = rig.sent.size();
            const size_t published = hostBroker.log.size();
            run(90000);
            for (const char* line :
                 {"zone_info 1", "zones", "trouble_memory", "sounder_status",
                  "panel_status", "alarm_memory", "panel_misc",
                  "zwb_list 1"}) {
                CHECK(rig.count(line, from) >= 1);
            }
            bool diagnostics = false;
            for (size_t index = published; index < hostBroker.log.size();
                 ++index) {
                diagnostics |=
                    hostBroker.log[index].topic == "base/test/diagnostic";
            }
            CHECK(diagnostics);
            CHECK(rig.bridge.zwave().available());
            set(name + "-door",
                "\"node\":9,\"property\":\"lock\",\"value\":\"unlocked\"");
            run(5000);
            CHECK(done(name + "-door"));
            size_t before = rig.sent.size();
            rig.message("panel/set", "DISARM");
            run(3000);
            CHECK(rig.at(before).line == "disarm 0");

            hostBroker.connected = false;
            run(20000);
            CHECK(hostBroker.connected);
            run(10000);
            CHECK(rig.topic("availability") == "online");
            CHECK(has(rig.topic("zwave/status"), "\"available\":true"));
            set(name + "-again",
                "\"node\":5,\"property\":\"on\",\"value\":false");
            before = rig.sent.size();
            rig.message("panel/set", "DISARM");
            run(8000);
            CHECK(rig.count("disarm 0", before) == 1);
            CHECK(done(name + "-again"));
            // No new hello, and no second unlock, in all that time.
            CHECK(rig.count("unlock ") == 1 && rig.count("zwb_hello") == 1);
        }
    }
}

// Without polls nothing has to change for weeks, and the next change must still
// be published.
static void testQuietWeeks() {
    hostMillis = 1000;
    Rig rig;
    savedListenOnly = true;
    rig.begin();
    rig.run(120000);
    const auto diagnostics = [] {
        size_t total = 0;
        for (const HostBroker::Message& entry : hostBroker.log) {
            if (entry.topic == "base/test/diagnostic") ++total;
        }
        return total;
    };
    const size_t before = diagnostics();
    CHECK(before > 0);
    for (int leap = 0; leap < 10; ++leap) {
        hostMillis += 3UL * 86400 * 1000;
        rig.run(10000);
    }
    CHECK(hostMillis > 1UL << 31 && diagnostics() == before);
    rig.panel.say(hostMillis, "UI TIMER lag 3");
    rig.run(60000);
    CHECK(diagnostics() > before);
    CHECK(rig.sent.empty());
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const struct {
        const char* name;
        void (*run)();
    } tests[] = {
        {"start", testStart}, {"stock panel", testStock},
        {"unlock text", testUnlockText}, {"glued text", testGluedText},
        {"glued unlock", testGluedUnlock},
        {"split lock answer", testSplitLockAnswer},
        {"restart status", testRestartStatus}, {"alarm first", testAlarmFirst},
        {"alarm in list", testAlarmInList},
        {"polls under load", testPollsUnderLoad}, {"re-lock", testRelock},
        {"telnet", testTelnet}, {"passthrough", testPassthrough},
        {"broker away", testBrokerAway}, {"ping", testBridgePing},
        {"panel ping", testPanelPing},
        {"ping while lagging", testPingWhileLagging},
        {"long uptime", testLongUptime},
        {"quiet weeks", testQuietWeeks},
    };
    for (const auto& test : tests) {
        const int before = failures;
        test.run();
        printf("%s %s\n", failures == before ? "ok    " : "FAILED", test.name);
    }
    printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
