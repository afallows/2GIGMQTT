// Host test of ZwaveService, ZwaveControl and ZwavePublisher together, against
// a simulated panel. run_tests.py builds and runs it, and checks that every
// payload it published is valid JSON. All devices are made up.

#include <string.h>

#include <algorithm>
#include <functional>
#include <set>

#include "ZwavePublisher.h"
#include "sim_panel.h"

static int failures = 0;
static int checks = 0;
static FILE* payloads = nullptr;

#define CHECK(condition)                                                    \
    do {                                                                    \
        ++checks;                                                           \
        if (!(condition)) {                                                 \
            ++failures;                                                     \
            printf("  FAILED %s:%d: %s\n", __func__, __LINE__, #condition); \
        }                                                                   \
    } while (false)

using std::string;

static bool has(const string& text, const string& part) {
    return text.find(part) != string::npos;
}

// The bridge around the service, with the same rules for the console as
// PanelBridge: a second between commands, five before a read.
struct Rig {
    SimPanel panel;
    ZwaveService service;
    ZwavePublisher publisher;
    uint32_t now = 1000000;
    uint32_t lastCommand = 0;
    uint32_t nextPublish = 0;
    bool busy = false;  // An alarm command waits.
    bool noReads = false;
    uint32_t lagFrom = 0;  // The last lag report, or 0.
    uint32_t pingHeld = 0;  // How long one has waited for nothing else.
    uint32_t pingHeldLongest = 0;
    bool mqtt = true;
    struct Sent {
        uint32_t at;
        string line;
    };
    std::vector<Sent> sent;
    std::map<string, std::set<string>> ids;  // Used for a request.
    std::map<string, string> retained;
    struct Published {
        string topic;
        string payload;
    };
    std::vector<Published> log;

    explicit Rig(uint32_t random = 100, uint32_t start = 1000000) {
        now = start;
        lastCommand = now - 60000;
        nextPublish = now;
        panel.startedMs = now - 100000;
        simDevices(panel);
        service.begin(random);
    }

    void record(const ZwavePublisher::Message& message) {
        log.push_back({message.topic, message.payload});
        retained[message.topic] = message.payload;
        if (message.payload[0] == '{') fprintf(payloads, "%s\n", message.payload);
        if (strcmp(message.topic, "zwave/status") == 0 &&
            has(message.payload, "\"available\":true")) {
            checkStatus(message.payload);
        }
    }

    // A reader removes what an available bridge does not list, and believes
    // what it does list.
    void checkStatus(const string& status) {
        std::set<int> listed;
        size_t at = status.find("\"nodes\":[") + 9;
        while (status[at] != ']') {
            listed.insert(atoi(status.c_str() + at));
            at = status.find_first_of(",]", at);
            if (status[at] == ',') ++at;
        }
        char prefix[16];
        for (int node = 1; node <= 232; ++node) {
            snprintf(prefix, sizeof(prefix), "zwave/%03d/", node);
            const bool complete = !retained[string(prefix) + "config"].empty() &&
                                  !retained[string(prefix) + "state"].empty() &&
                                  !retained[string(prefix) + "availability"].empty();
            CHECK(listed.count(node) == 0 || complete);
            CHECK(listed.count(node) != 0 ||
                  retained[string(prefix) + "config"].empty());
        }
    }

    void step() {
        now += 5;
        while (!panel.output.empty() &&
               static_cast<int32_t>(now - panel.output.front().at) >= 0) {
            const string line = panel.output.front().line;
            panel.output.pop_front();
            CHECK(service.handleLine(line.data(), line.size(), now) ==
                  has(line, "ZWB1 "));
            if (has(line, "UI TIMER lag")) lagFrom = now;
        }
        if (now - lagFrom >= 60000) lagFrom = 0;
        service.pauseReads(lagFrom != 0);
        service.loop(now);
        const bool held =
            service.available() && !busy &&
            (service.pingNext(now) || service.control().pingToPoll(now) != 0);
        pingHeld = held ? pingHeld + 5 : 0;
        pingHeldLongest = std::max(pingHeldLongest, pingHeld);
        if (service.link() == ZwaveLink::Open && !busy &&
            now - lastCommand >= 1000) {
            const char* line = service.nextCommand(now);
            if (line == nullptr && lagFrom == 0 && !noReads &&
                now - lastCommand >= 5000) {
                line = service.nextRead(now);
            }
            if (line != nullptr) {
                sent.push_back({now, line});
                pingHeld = 0;
                service.sent(now);
                if (has(line, "zwb_set") && !has(line, "zwb_set 0 ")) {
                    ids[service.control().activeRequestId()].insert(
                        simSplit(sent.back().line)[1]);
                }
                lastCommand = now;
                panel.receive(sent.back().line, now);
            }
        }
        if (mqtt && static_cast<int32_t>(now - nextPublish) >= 0) {
            nextPublish = now + 25;
            ZwavePublisher::Message message;
            if (publisher.next(service, now, message)) {
                record(message);
                publisher.published(service, now);
            }
        }
    }
    void run(uint32_t ms) {
        for (uint32_t passed = 0; passed < ms; passed += 5) step();
    }
    bool runUntil(const std::function<bool()>& done, uint32_t limit) {
        for (uint32_t passed = 0; passed < limit; passed += 5) {
            if (done()) return true;
            step();
        }
        return done();
    }
    void link(ZwaveLink state) { service.setLink(state, now); }
    void start() {
        link(ZwaveLink::Locked);
        link(ZwaveLink::Open);
        CHECK(runUntil([this] { return has(retained["zwave/status"],
                                           "\"available\":true"); }, 120000));
        run(5000);
    }
    void request(const string& json) {
        service.request(json.data(), json.size(), now);
    }
    void ping(const string& id, int node) {
        pingText("{\"node\":" + std::to_string(node) + ",\"request_id\":\"" +
                 id + "\"}");
    }
    void pingText(const string& json) {
        service.request(json.data(), json.size(), now, true);
    }
    string pingStory(const string& id) const {
        return story(id, "zwave/ping_status");
    }
    void command(const string& id, int node, int channel,
                 const string& property, const string& value) {
        request("{\"node\":" + std::to_string(node) +
                ",\"channel\":" + std::to_string(channel) + ",\"property\":\"" +
                property + "\",\"value\":" + value + ",\"request_id\":\"" + id +
                "\"}");
    }
    // All statuses of a request, such as "sent accepted done".
    string story(const string& id,
                 const string& topic = "zwave/command_status") const {
        string found;
        for (const Published& entry : log) {
            if (entry.topic != topic ||
                !has(entry.payload, "\"request_id\":\"" + id + "\"")) {
                continue;
            }
            const auto field = [&entry](const string& name) {
                const size_t at = entry.payload.find("\"" + name + "\":\"") +
                                  name.size() + 4;
                return entry.payload.substr(
                    at, entry.payload.find('"', at) - at);
            };
            if (!found.empty()) found += ' ';
            found += field("status");
            if (!field("reason").empty()) found += ":" + field("reason");
        }
        return found;
    }
    int count(const string& part, size_t from = 0) const {
        int total = 0;
        for (size_t index = from; index < sent.size(); ++index) {
            if (has(sent[index].line, part)) ++total;
        }
        return total;
    }
    string at(size_t index) const {
        return index < sent.size() ? sent[index].line : "nothing";
    }
    // Exactly this line.
    int lines(const string& line, size_t from = 0) const {
        int total = 0;
        for (size_t index = from; index < sent.size(); ++index) {
            if (sent[index].line == line) ++total;
        }
        return total;
    }
    int ran(const string& id) {
        int total = 0;
        for (const string& used : ids[id]) total += panel.ran[used];
        return total;
    }
    string& topic(const string& name) { return retained[name]; }
    bool available() const { return service.available(); }
};

static void testStart() {
    Rig rig;
    rig.run(1000);
    CHECK(has(rig.topic("zwave/status"),
              "\"supported\":null,\"available\":false,\"control\":false"));
    CHECK(rig.sent.empty());
    rig.start();
    CHECK(rig.sent[0].line == "zwb_hello" && rig.sent[1].line == "zwb_push 1" &&
          rig.sent[2].line == "zwb_list 1");
    CHECK(rig.count("zwb_list") >= 2);
    for (size_t index = 1; index < rig.sent.size(); ++index) {
        CHECK(rig.sent[index].at - rig.sent[index - 1].at >= 5000);
    }
    CHECK(rig.topic("zwave/status") ==
          "{\"supported\":true,\"available\":true,\"control\":true,"
          "\"interface\":1,\"panel_build\":20010,\"nodes\":[5,6,9,14,20,30],"
          "\"device_count\":6,\"lists\":1,\"damaged_records\":0,"
          "\"lost_pushes\":0}");
    CHECK(rig.topic("zwave/030/config") ==
          "{\"node\":30,\"kind\":\"thermostat\",\"name\":\"Living\","
          "\"channels\":1,\"security\":\"s2a\",\"zone\":0,"
          "\"controllable\":true,\"capabilities\":{"
          "\"mode\":[\"off\",\"heat\",\"cool\"],\"fan\":[\"auto\",\"on\"],"
          "\"heat\":{\"min\":45.0,\"max\":85.0,\"step\":1.0},"
          "\"cool\":{\"min\":60.0,\"max\":null,\"step\":1.0}}}");
    CHECK(has(rig.topic("zwave/009/config"),
              "\"name\":\"Side \\\"A\\\\B\\\" Door\""));
    CHECK(rig.topic("zwave/009/state") ==
          "{\"values\":{\"lock\":{\"value\":\"locked\",\"source\":\"rep\"},"
          "\"bat\":{\"value\":80,\"source\":\"old\"}}}");
    CHECK(rig.topic("zwave/020/state") == "{\"values\":{}}");
    CHECK(rig.topic("zwave/020/1/state") ==
          "{\"values\":{\"on\":{\"value\":false,\"source\":\"old\"}}}");
    CHECK(rig.topic("zwave/020/2/state") ==
          "{\"values\":{\"on\":{\"value\":null,\"source\":\"old\"}}}");
    CHECK(rig.topic("zwave/014/availability") == "offline");
    CHECK(rig.topic("zwave/005/availability") == "online");
    CHECK(has(rig.topic("zwave/014/config"), "\"zone\":20"));
    CHECK(has(rig.topic("zwave/030/state"),
              "\"temp\":{\"value\":70.5,\"source\":\"rep\"},"
              "\"unit\":{\"value\":\"F\",\"source\":\"rep\"}"));

    // Quiet until the regular list.
    const size_t before = rig.sent.size();
    const size_t published = rig.log.size();
    rig.run(540000);
    CHECK(rig.sent.size() == before && rig.log.size() == published);
    rig.run(120000);
    CHECK(rig.lines("zwb_list 1", before) == 1 &&
          rig.count("zwb_hello", before) == 0);
    CHECK(has(rig.topic("zwave/status"), "\"lists\":2"));
    // Nothing else had changed.
    CHECK(rig.log.size() == published + 1);
}

// The first firmware only shows devices, and right after a start it knows
// little about them.
static void testStatusOnly() {
    Rig rig;
    rig.panel.control = false;
    SimDevice& thermostat = rig.panel.devices[30];
    thermostat.name = "-";
    for (SimValue& value : thermostat.values) {
        value.value = "-";
        value.source = "old";
    }
    thermostat.capabilities = {"p=mode vals=-", "p=fan vals=-",
                               "p=heat min=- max=- step=-",
                               "p=cool min=- max=- step=-"};
    rig.start();
    CHECK(has(rig.topic("zwave/status"),
              "\"available\":true,\"control\":false"));
    CHECK(has(rig.topic("zwave/status"), "\"damaged_records\":0"));
    CHECK(has(rig.topic("zwave/030/config"),
              "\"capabilities\":{\"mode\":[],\"fan\":[],"
              "\"heat\":{\"min\":null,\"max\":null,\"step\":null},"
              "\"cool\":{\"min\":null,\"max\":null,\"step\":null}}"));
    CHECK(has(rig.topic("zwave/030/state"),
              "\"temp\":{\"value\":null,\"source\":\"old\"}"));
    rig.command("a", 5, 0, "on", "true");
    rig.run(60000);
    CHECK(rig.story("a") == "failed:unsupported");
    CHECK(rig.count("zwb_set") == 0 && rig.count("zwb_poll") == 0);
}

static void testStock() {
    Rig rig;
    rig.panel.stock = true;
    rig.link(ZwaveLink::Open);
    rig.run(120000);
    CHECK(rig.sent.size() == 3 && rig.count("zwb_hello") == 3);
    CHECK(rig.sent[1].at - rig.sent[0].at >= 30000 &&
          rig.sent[1].at - rig.sent[0].at < 30100 &&
          rig.sent[2].at - rig.sent[1].at >= 30000);
    CHECK(has(rig.topic("zwave/status"),
              "\"supported\":false,\"available\":false"));
    // The same link, as after the five-minute check.
    for (int check = 0; check < 20; ++check) {
        rig.run(300000);
        rig.link(ZwaveLink::Open);
    }
    CHECK(rig.sent.size() == 3);
    rig.command("a1", 5, 0, "on", "true");
    rig.run(1000);
    CHECK(rig.story("a1") == "failed:unsupported");
    CHECK(rig.retained.size() == 2);
    // A new unlock asks again.
    rig.link(ZwaveLink::Locked);
    rig.link(ZwaveLink::Open);
    rig.run(100000);
    CHECK(rig.sent.size() == 6);
    // Firmware with the interface arrives.
    rig.panel.stock = false;
    rig.start();
    CHECK(rig.available());
}

static void testListRestart() {
    Rig rig;
    rig.link(ZwaveLink::Open);
    CHECK(rig.runUntil([&rig] { return rig.count("zwb_list") == 2; }, 60000));
    rig.panel.restart(rig.now);
    rig.panel.hello(rig.now + 100);
    const size_t before = rig.sent.size();
    rig.run(1000);
    CHECK(!rig.available());
    rig.run(60000);
    CHECK(rig.sent[before].line == "zwb_push 1" &&
          rig.sent[before + 1].line == "zwb_list 1");
    CHECK(rig.available());

    // No hello this time: the end of the next list gives it away.
    rig.panel.restart(rig.now);
    rig.run(600000);
    CHECK(rig.count("zwb_hello") == 2);
    CHECK(rig.runUntil([&rig] { return rig.available(); }, 60000));
}

static void testRelock() {
    Rig rig;
    rig.start();
    // Same start of the panel: still a fresh hello and a whole list, before
    // which nothing counts as known.
    rig.link(ZwaveLink::Locked);
    rig.run(200);
    CHECK(has(rig.topic("zwave/status"), "\"available\":false"));
    CHECK(has(rig.topic("zwave/status"), "\"nodes\":[5,6,9,14,20,30]"));
    const size_t before = rig.sent.size();
    rig.run(20000);
    CHECK(rig.sent.size() == before);
    rig.link(ZwaveLink::Open);
    rig.run(8000);
    CHECK(rig.sent[before].line == "zwb_hello" && !rig.available());
    rig.command("early", 5, 0, "on", "true");
    rig.run(60000);
    CHECK(rig.story("early") == "failed:unavailable");
    CHECK(rig.available() && rig.lines("zwb_list 1", before) == 1);

    // A known panel that stops answering is asked again, and never loses its
    // devices.
    rig.link(ZwaveLink::Locked);
    rig.link(ZwaveLink::Open);
    rig.panel.stock = true;
    rig.run(100000);
    CHECK(has(rig.topic("zwave/status"), "\"supported\":false"));
    CHECK(has(rig.topic("zwave/status"), "\"nodes\":[5,6,9,14,20,30]"));
    const int hellos = rig.count("zwb_hello");
    rig.run(300000);
    CHECK(rig.count("zwb_hello") == hellos);
    rig.panel.stock = false;
    rig.run(400000);
    CHECK(rig.available());
}

static void testCommand() {
    Rig rig;
    rig.start();
    const size_t before = rig.log.size();
    rig.command("Ab-1_Z", 20, 2, "on", "true");
    rig.run(3000);
    CHECK(rig.story("Ab-1_Z") == "sent accepted done");
    CHECK(rig.log[before].payload ==
          "{\"request_id\":\"Ab-1_Z\",\"node\":20,\"channel\":2,"
          "\"property\":\"on\",\"status\":\"sent\",\"reason\":\"\"}");
    CHECK(has(rig.sent.back().line, "zwb_set 101 20 2 on 1 "));
    CHECK(has(rig.topic("zwave/020/2/state"),
              "{\"value\":true,\"source\":\"rep\"}"));
    CHECK(has(rig.topic("zwave/020/1/state"), "\"value\":false"));

    rig.command("lock", 9, 0, "lock", "\"unlocked\"");
    rig.command("heat", 30, 0, "heat", "70.0");
    rig.command("mode", 30, 0, "mode", "\"cool\"");
    rig.command("level", 6, 0, "level", "99");
    // Spaces, another order and no channel or request_id.
    rig.request(" { \"value\" : false , \"property\":\"on\",\"node\":5 }\r\n");
    rig.run(10000);
    for (const char* id : {"lock", "heat", "mode", "level", ""}) {
        CHECK(rig.story(id) == "sent accepted done");
    }
    CHECK(has(rig.topic("zwave/009/state"), "\"value\":\"unlocked\""));
    CHECK(has(rig.topic("zwave/030/state"), "\"heat\":{\"value\":70.0"));
    CHECK(rig.panel.operated == 6);
}

static void testRefused() {
    Rig rig;
    rig.start();
    const size_t before = rig.sent.size();
    const struct {
        const char* json;
        const char* reason;
    } bad[] = {
        {"on", "invalid"},
        {"{", "invalid"},
        {"{}", "invalid"},
        {"[1]", "invalid"},
        {"{\"node\":5,\"property\":\"on\",\"value\":true", "invalid"},
        {"{\"node\":5,\"property\":\"on\",\"value\":true}}", "invalid"},
        {"{\"node\":5,\"property\":\"on\",\"value\":true,}", "invalid"},
        {"{\"node\":5,\"property\":\"on\"}", "invalid"},
        {"{\"node\":5,\"node\":6,\"property\":\"on\",\"value\":true}",
         "invalid"},
        {"{\"node\":5,\"property\":\"on\",\"value\":{\"a\":1}}", "invalid"},
        {"{\"node\":5,\"property\":\"on\",\"value\":tru}", "invalid"},
        {"{\"node\":\"5\",\"property\":\"on\",\"value\":true}", "invalid"},
        {"{\"node\":05,\"property\":\"on\",\"value\":true}", "invalid"},
        {"{\"node\":5e0,\"property\":\"on\",\"value\":true}", "invalid"},
        {"{\"node\":5.5,\"property\":\"on\",\"value\":true}", "invalid"},
        {"{\"node\":5,\"property\":7,\"value\":true}", "invalid"},
        {"{\"node\":5,\"extra\":1,\"property\":\"on\",\"value\":true}",
         "invalid"},
        {"{\"node\":5,\"property\":\"on\",\"value\":true,"
         "\"request_id\":\"a b\"}", "invalid"},
        {"{\"node\":5,\"property\":\"on\",\"value\":true,"
         "\"request_id\":\"012345678901234567890123456789012\"}", "invalid"},
        {"{\"node\":5,\"property\":\"on\",\"value\":true,"
         "\"request_id\":\"a\\\"b\"}", "invalid"},
        {"{\"node\":0,\"property\":\"on\",\"value\":true}", "node"},
        {"{\"node\":233,\"property\":\"on\",\"value\":true}", "node"},
        {"{\"node\":4294967301,\"property\":\"on\",\"value\":true}", "node"},
        {"{\"node\":7,\"property\":\"on\",\"value\":true}", "node"},
        {"{\"node\":20,\"channel\":3,\"property\":\"on\",\"value\":true}",
         "node"},
        {"{\"node\":20,\"channel\":256,\"property\":\"on\",\"value\":true}",
         "node"},
        {"{\"node\":20,\"property\":\"on\",\"value\":true}", "property"},
        {"{\"node\":5,\"property\":\"ON\",\"value\":true}", "property"},
        {"{\"node\":5,\"property\":\"level\",\"value\":5}", "property"},
        {"{\"node\":30,\"property\":\"temp\",\"value\":70}", "property"},
        {"{\"node\":5,\"property\":\"on\",\"value\":1}", "value"},
        {"{\"node\":5,\"property\":\"on\",\"value\":null}", "value"},
        {"{\"node\":6,\"property\":\"level\",\"value\":100}", "value"},
        {"{\"node\":6,\"property\":\"level\",\"value\":-1}", "value"},
        {"{\"node\":6,\"property\":\"level\",\"value\":1.5}", "value"},
        {"{\"node\":6,\"property\":\"level\",\"value\":65541}", "value"},
        {"{\"node\":6,\"property\":\"level\",\"value\":4294967301}", "value"},
        {"{\"node\":9,\"property\":\"lock\",\"value\":\"jammed\"}", "value"},
        {"{\"node\":9,\"property\":\"lock\",\"value\":\"-\"}", "value"},
        {"{\"node\":9,\"property\":\"lock\",\"value\":\"unlocked 1\"}",
         "value"},
        {"{\"node\":30,\"property\":\"mode\",\"value\":\"auto\"}", "value"},
        {"{\"node\":30,\"property\":\"heat\",\"value\":68.5}", "value"},
        {"{\"node\":30,\"property\":\"heat\",\"value\":68.04}", "value"},
        {"{\"node\":30,\"property\":\"heat\",\"value\":90}", "value"},
    };
    for (const auto& test : bad) {
        rig.log.clear();
        rig.request(test.json);
        rig.run(100);
        const string expected = string("failed:") + test.reason;
        if (rig.story("") != expected) printf("  %s\n", test.json);
        CHECK(rig.story("") == expected);
    }
    // The id comes back although the rest is wrong.
    rig.request("{\"node\":5,\"what\":1,\"request_id\":\"keep\"}");
    rig.request("{\"node\":5,\"property\":\"on\",\"value\":1,"
                "\"request_id\":\"type\"}");
    rig.request(string(300, ' '));
    rig.request("");
    rig.log.clear();
    rig.run(200);
    CHECK(rig.story("keep") == "failed:invalid");
    CHECK(rig.story("type") == "failed:value");
    CHECK(rig.log.size() == 3);

    rig.panel.devices[5].controllable = 0;
    rig.panel.announce(5, rig.now);
    rig.run(200);
    rig.command("fixed", 5, 0, "on", "true");
    rig.run(200);
    CHECK(rig.story("fixed") == "failed:not_controllable");
    CHECK(has(rig.topic("zwave/005/config"), "\"controllable\":false"));
    CHECK(rig.count("zwb_set", before) == 0);

    Rig shows;
    shows.panel.control = false;
    shows.start();
    CHECK(has(shows.topic("zwave/status"), "\"control\":false"));
    shows.command("x", 5, 0, "on", "true");
    shows.run(200);
    CHECK(shows.story("x") == "failed:unsupported");
}

static void testLostAck() {
    Rig rig;
    rig.start();
    rig.panel.loseAcks = 1;
    rig.panel.loseResults = 1;
    size_t before = rig.sent.size();
    rig.command("a", 5, 0, "on", "true");
    rig.run(6000);
    CHECK(rig.story("a") == "sent accepted done");
    CHECK(rig.count("zwb_set", before) == 2 &&
          rig.sent[before].line == rig.sent[before + 1].line);
    CHECK(rig.sent[before + 1].at - rig.sent[before].at >= 3000 &&
          rig.sent[before + 1].at - rig.sent[before].at < 3100);
    CHECK(rig.panel.operated == 1);

    // The result arrives, but no ack ever does.
    rig.panel.loseAcks = 1;
    before = rig.sent.size();
    rig.command("b", 5, 0, "on", "false");
    rig.run(6000);
    CHECK(rig.story("b") == "sent done" && rig.count("zwb_set", before) == 1);

    // Nothing arrives.
    rig.panel.loseAcks = rig.panel.loseResults = 99;
    before = rig.sent.size();
    rig.command("c", 5, 0, "on", "true");
    rig.run(35000);
    CHECK(rig.story("c") == "sent" && rig.count("zwb_set", before) == 2);
    rig.run(10000);
    CHECK(rig.story("c") == "sent no_answer");
    CHECK(rig.count("zwb_set", before) == 2);
    CHECK(rig.panel.polled == std::vector<int>{5});
    CHECK(rig.panel.operated == 3);

    // Held up by an alarm command until the line is too old to repeat.
    before = rig.sent.size();
    rig.command("d", 5, 0, "on", "false");
    rig.run(500);
    rig.busy = true;
    rig.run(12000);
    rig.busy = false;
    rig.run(40000);
    CHECK(rig.count("zwb_set", before) == 1);
    CHECK(rig.story("d") == "sent no_answer");
}

static void testLostResult() {
    Rig rig;
    rig.start();
    rig.panel.neverAct = true;
    rig.command("lock", 9, 0, "lock", "\"unlocked\"");
    rig.run(500);
    CHECK(rig.story("lock") == "sent accepted");
    // Others do not wait for it.
    rig.panel.neverAct = false;
    rig.command("other", 5, 0, "on", "true");
    rig.run(2000);
    CHECK(rig.story("other") == "sent accepted done");
    rig.run(27000);
    CHECK(rig.story("lock") == "sent accepted");
    rig.run(8000);
    CHECK(rig.story("lock") == "sent accepted no_answer");
    CHECK(rig.count(" lock unlocked ") == 1 && rig.count("zwb_poll 9") == 1);
    rig.run(60000);
    CHECK(rig.count("zwb_poll") == 1);

    rig.panel.resultWord = "time";
    rig.command("time", 9, 0, "lock", "\"unlocked\"");
    rig.run(8000);
    CHECK(rig.story("time") == "sent accepted no_answer" &&
          rig.count("zwb_poll 9") == 2);
    rig.panel.resultWord = "fail";
    rig.command("fail", 9, 0, "lock", "\"unlocked\"");
    rig.run(8000);
    CHECK(rig.story("fail") == "sent accepted failed:device" &&
          rig.count("zwb_poll") == 2);
}

static void testRefusals() {
    Rig rig;
    rig.start();
    const struct {
        const char* panel;
        const char* mqtt;
    } reasons[] = {
        {"late", "late"}, {"args", "invalid"}, {"node", "node"},
        {"prop", "property"}, {"value", "value"}, {"busy", "busy"},
        {"dead", "dead"}, {"new", "device"},
    };
    for (const auto& reason : reasons) {
        rig.panel.refusal = reason.panel;
        const size_t before = rig.sent.size();
        rig.command(reason.panel, 5, 0, "on", "true");
        rig.run(8000);  // The hello that follows "late" included.
        CHECK(rig.story(reason.panel) ==
              string("sent failed:") + reason.mqtt);
        CHECK(rig.count("zwb_set", before) == 1);
    }
    CHECK(rig.panel.operated == 0);
}

static void testDamaged() {
    Rig rig;
    rig.start();
    rig.panel.damageCommands = 1;
    size_t before = rig.sent.size();
    rig.command("once", 5, 0, "on", "true");
    rig.run(3000);
    CHECK(rig.story("once") == "sent accepted done");
    CHECK(rig.count("zwb_set", before) == 2 &&
          rig.sent[before].line == rig.sent[before + 1].line);

    rig.panel.damageCommands = 2;
    before = rig.sent.size();
    rig.command("twice", 5, 0, "on", "false");
    rig.run(5000);
    CHECK(rig.story("twice") == "sent failed:damaged");
    CHECK(rig.count("zwb_set", before) == 2 && rig.panel.operated == 1);

    // Two answers to one line don't make two damaged lines.
    rig.panel.answerDamageTwice = true;
    rig.panel.loseAcks = rig.panel.loseResults = 1;
    rig.command("ran", 9, 0, "lock", "\"unlocked\"");
    rig.run(1000);
    rig.panel.damageCommands = 1;
    rig.run(8000);
    CHECK(rig.story("ran") == "sent" && rig.ran("ran") == 1);
    rig.run(35000);
    CHECK(rig.story("ran") == "sent no_answer");
    // More answers than lines: there is no telling what they were about.
    rig.panel.damageCommands = 2;
    rig.command("unclear", 5, 0, "on", "true");
    rig.run(45000);
    CHECK(rig.story("unclear") == "sent no_answer");
    rig.panel.answerDamageTwice = false;

    // The first one ran but its ack was lost; the repeat was damaged. That is
    // no failure, because the device did act.
    rig.panel.loseAcks = 1;
    rig.panel.neverAct = true;
    rig.command("mixed", 9, 0, "lock", "\"unlocked\"");
    rig.run(1000);
    rig.panel.damageCommands = 1;
    rig.run(4000);
    CHECK(rig.story("mixed") == "sent");
    rig.run(35000);
    CHECK(rig.story("mixed") == "sent no_answer");
}

static void testDuplicate() {
    Rig rig;
    rig.start();
    rig.panel.refuseIds = 1;
    const size_t before = rig.sent.size();
    rig.command("a", 5, 0, "on", "true");
    rig.run(4000);
    CHECK(rig.story("a") == "sent accepted done");
    CHECK(has(rig.sent[before].line, "zwb_set 101 ") &&
          has(rig.sent[before + 1].line, "zwb_set 118 "));
    rig.panel.refuseIds = 2;
    rig.command("b", 5, 0, "on", "false");
    rig.run(4000);
    CHECK(rig.story("b") == "sent failed:busy");
    CHECK(rig.panel.operated == 1);
}

static void testResultFirst() {
    Rig rig;
    rig.start();
    rig.panel.resultFirst = true;
    rig.command("a", 5, 0, "on", "true");
    rig.run(200);
    CHECK(has(rig.topic("zwave/005/state"), "\"value\":false"));
    rig.run(3000);
    CHECK(rig.story("a") == "sent accepted done");
    CHECK(has(rig.topic("zwave/005/state"), "\"value\":true"));
}

static void testCommandRestart() {
    Rig rig;
    rig.start();
    rig.panel.neverAct = true;
    rig.command("sent", 5, 0, "on", "true");
    rig.run(1500);
    rig.panel.loseAcks = 1;
    rig.command("unheard", 6, 0, "level", "1");
    rig.run(1100);
    rig.command("waiting", 9, 0, "lock", "\"locked\"");
    rig.panel.restart(rig.now);
    rig.panel.hello(rig.now + 50);
    rig.run(1000);
    CHECK(rig.story("sent") == "sent accepted no_answer:restart");
    CHECK(rig.story("unheard") == "sent no_answer:restart");
    CHECK(rig.story("waiting") == "");
    rig.run(60000);
    CHECK(rig.story("waiting") == "expired");
    CHECK(rig.count("zwb_set") == 2 && rig.panel.polled.empty());

    // The debug console locks while a command is out.
    rig.command("locked", 5, 0, "on", "true");
    rig.run(1500);
    rig.link(ZwaveLink::Locked);
    rig.run(200);
    CHECK(rig.story("locked") == "sent accepted no_answer:restart");
}

static void testBurst() {
    Rig rig;
    rig.start();
    rig.panel.resultDelayMs = 8000;  // Several run at the same time.
    const size_t before = rig.sent.size();
    for (int index = 0; index < 40; ++index) {
        rig.command("r" + std::to_string(index), 5, 0, "on",
                    index % 2 == 0 ? "true" : "false");
    }
    rig.run(70000);
    int done = 0;
    int expired = 0;
    int busy = 0;
    for (int index = 0; index < 40; ++index) {
        const string story = rig.story("r" + std::to_string(index));
        done += story == "sent accepted done";
        expired += story == "expired";
        busy += story == "failed:busy";
    }
    CHECK(busy == 8 && done >= 28 && done + expired == 32);
    for (size_t index = before + 1; index < rig.sent.size(); ++index) {
        CHECK(rig.sent[index].at - rig.sent[index - 1].at >= 1000);
    }

    // Far more than fits: the refusals run out, but nothing breaks.
    rig.log.clear();
    for (int index = 0; index < 200; ++index) {
        rig.command("f" + std::to_string(index), 5, 0, "on", "true");
    }
    CHECK(rig.service.control().droppedCount() == 120);
    rig.run(70000);
    for (int index = 0; index < 80; ++index) {
        const string story = rig.story("f" + std::to_string(index));
        CHECK(story == "sent accepted done" || story == "expired" ||
              story == "failed:busy");
    }

    // Statuses wait for the broker, each exactly once.
    rig.mqtt = false;
    for (int index = 0; index < 10; ++index) {
        rig.command("m" + std::to_string(index), 5, 0, "on", "true");
    }
    rig.run(40000);
    rig.publisher.reset();
    rig.mqtt = true;
    rig.run(5000);
    for (int index = 0; index < 10; ++index) {
        CHECK(rig.story("m" + std::to_string(index)) == "sent accepted done");
    }
}

static void testExpiry() {
    Rig rig;
    rig.start();
    const size_t before = rig.sent.size();
    rig.busy = true;
    rig.command("lock", 9, 0, "lock", "\"unlocked\"");
    rig.command("light", 5, 0, "on", "true");
    rig.run(9900);
    CHECK(rig.story("lock") == "" && rig.sent.size() == before);
    rig.run(300);
    CHECK(rig.story("lock") == "expired" && rig.story("light") == "");
    rig.run(19600);
    CHECK(rig.story("light") == "");
    rig.run(400);
    CHECK(rig.story("light") == "expired");
    rig.busy = false;
    rig.run(5000);
    CHECK(rig.count("zwb_set", before) == 0 && rig.panel.operated == 0);

    // The line's own expiry is from when it is sent, not from the message.
    rig.busy = true;
    rig.command("late", 5, 0, "on", "true");
    rig.run(20000);
    rig.busy = false;
    rig.run(3000);
    CHECK(rig.story("late") == "sent accepted done");
}

static void testListenOnly() {
    Rig rig;
    rig.start();
    rig.panel.neverAct = true;
    rig.command("sent", 5, 0, "on", "true");
    rig.run(1100);
    rig.busy = true;
    rig.command("waiting", 9, 0, "lock", "\"unlocked\"");
    rig.run(100);
    rig.link(ZwaveLink::Off);
    rig.busy = false;
    const size_t before = rig.sent.size();
    // As for passthrough: all in one go, before the connection closes.
    ZwavePublisher::Message message;
    int farewells = 0;
    while (rig.publisher.nextFarewell(rig.service, message)) {
        rig.record(message);
        rig.publisher.published(rig.service, rig.now);
        ++farewells;
    }
    CHECK(farewells == 3);
    CHECK(rig.story("sent") == "sent accepted no_answer:restart");
    CHECK(rig.story("waiting") == "failed:unavailable");
    CHECK(has(rig.topic("zwave/status"), "\"available\":false"));
    rig.command("refused", 5, 0, "on", "true");
    rig.run(700000);
    CHECK(rig.story("refused") == "failed:unavailable");
    CHECK(rig.sent.size() == before);
    // Changes still come in.
    rig.panel.change(5, 0, "on", "1", rig.now);
    rig.run(100);
    CHECK(has(rig.topic("zwave/005/state"), "\"value\":true"));
}

static void testRemoval() {
    Rig rig;
    rig.start();
    rig.panel.remove(20, rig.now);
    size_t before = rig.log.size();
    rig.run(300);
    const char* const topics[] = {"zwave/020/config", "zwave/020/state",
                                  "zwave/020/availability",
                                  "zwave/020/1/state", "zwave/020/2/state"};
    for (size_t index = 0; index < 5; ++index) {
        CHECK(rig.log[before + index].topic == topics[index] &&
              rig.log[before + index].payload.empty());
    }
    CHECK(rig.log[before + 5].topic == "zwave/status" &&
          has(rig.log[before + 5].payload, "\"nodes\":[5,6,9,14,30]"));
    CHECK(rig.log.size() == before + 6);

    // The number now belongs to another kind: not listed in between.
    rig.panel.devices[5] = {"lock", 1, "New", {{0, "lock", "locked", "rep"}}};
    rig.panel.announce(5, rig.now);
    before = rig.log.size();
    rig.run(10000);
    std::vector<string> order;
    for (size_t index = before; index < rig.log.size(); ++index) {
        const string& payload = rig.log[index].payload;
        order.push_back(rig.log[index].topic +
                        (payload.empty()                       ? " cleared"
                         : has(payload, "\"nodes\":[5,6,9,14,30]") ? " with"
                         : has(payload, "\"nodes\":[6,9,14,30]")   ? " without"
                                                                   : ""));
    }
    CHECK(order[0] == "zwave/005/config cleared" &&
          order[3] == "zwave/status without" &&
          order[4] == "zwave/005/config");
    CHECK(order.back() == "zwave/status with" ||
          order.back() == "zwave/005/state");
    CHECK(has(rig.topic("zwave/005/state"), "\"lock\":{\"value\":\"locked\""));
    CHECK(has(rig.topic("zwave/status"), "\"nodes\":[5,6,9,14,30]"));
}

static void testRelayPause() {
    Rig rig;
    rig.start();
    // One channel for a while: the relay topics stay.
    rig.panel.devices[20] = {"switch", 1, "Box", {{0, "on", "1", "rep"}}};
    rig.panel.devices[20].controllable = 0;
    rig.panel.announce(20, rig.now);
    rig.run(10000);
    CHECK(has(rig.topic("zwave/020/config"), "\"channels\":1"));
    CHECK(!rig.topic("zwave/020/1/state").empty());
    CHECK(has(rig.topic("zwave/020/state"), "\"value\":true"));
    rig.panel.devices[20] = {
        "switch", 2, "Box", {{1, "on", "1", "rep"}, {2, "on", "0", "rep"}}};
    rig.panel.announce(20, rig.now);
    rig.run(10000);
    CHECK(rig.topic("zwave/020/state") == "{\"values\":{}}");
    CHECK(has(rig.topic("zwave/020/1/state"), "\"value\":true"));
    // Removed for good: all of them go.
    rig.panel.remove(20, rig.now);
    rig.run(1000);
    CHECK(rig.topic("zwave/020/1/state").empty() &&
          rig.topic("zwave/020/2/state").empty());
}

static void testMemory() {
    Rig first;
    first.start();
    CHECK(first.publisher.takeMemoryChange() &&
          !first.publisher.takeMemoryChange());
    uint8_t memory[ZwavePublisher::kMemorySize];
    const size_t length = first.publisher.saveMemory(memory);
    CHECK(length == 18);
    first.run(700000);
    CHECK(!first.publisher.takeMemoryChange());

    // The bridge restarts. Meanwhile one device went and one became another.
    Rig second;
    second.retained = first.retained;
    second.publisher.restoreMemory(memory, length);
    second.panel.devices.erase(20);
    second.panel.devices[5] = {"lock", 1, "New",
                               {{0, "lock", "locked", "rep"}}};
    second.run(2000);
    CHECK(!second.topic("zwave/020/config").empty());
    second.start();
    // One list without the device is not enough. It keeps its place, but its
    // old values don't pass for current ones.
    CHECK(second.topic("zwave/020/config") == first.topic("zwave/020/config"));
    CHECK(second.topic("zwave/020/availability") == "offline");
    CHECK(has(second.topic("zwave/status"), "\"nodes\":[5,6,9,14,20,30]"));
    CHECK(second.service.devices().listCount() == 1);
    second.run(75000);
    CHECK(second.service.devices().listCount() == 2);
    CHECK(has(second.topic("zwave/status"), "\"nodes\":[5,6,9,14,30]"));
    for (const char* topic : {"zwave/020/config", "zwave/020/state",
                              "zwave/020/availability", "zwave/020/1/state",
                              "zwave/020/2/state"}) {
        CHECK(second.topic(topic).empty());
    }
    CHECK(has(second.topic("zwave/005/config"), "\"kind\":\"lock\""));
    CHECK(has(second.topic("zwave/005/state"), "\"lock\""));
    CHECK(second.publisher.takeMemoryChange());
    CHECK(second.publisher.saveMemory(memory) == 15);

    // Missing from the first list only.
    Rig third;
    third.retained = first.retained;
    CHECK(first.publisher.saveMemory(memory) == length);
    third.publisher.restoreMemory(memory, length);
    const SimDevice box = third.panel.devices[20];
    third.panel.devices.erase(20);
    third.run(2000);
    third.start();
    CHECK(third.topic("zwave/020/availability") == "offline");
    third.panel.devices[20] = box;
    third.run(75000);
    CHECK(third.topic("zwave/020/availability") == "online");
    for (const Rig::Published& entry : third.log) {
        CHECK(entry.topic != "zwave/020/config" || !entry.payload.empty());
        CHECK(!has(entry.payload, "\"available\":true") ||
              has(entry.payload, "\"nodes\":[5,6,9,14,20,30]"));
    }

    // Rubbish in flash does no harm.
    ZwavePublisher publisher;
    const uint8_t rubbish[] = {0, 1, 1, 255, 1, 1, 5, 99, 1, 5, 0, 0, 7, 1};
    publisher.restoreMemory(rubbish, sizeof(rubbish));
    CHECK(publisher.saveMemory(memory) == 0);
}

static void testReconnect() {
    Rig rig;
    rig.start();
    const std::map<string, string> before = rig.retained;
    rig.retained.clear();
    rig.publisher.reset();
    rig.run(5000);
    std::map<string, string> after = rig.retained;
    for (const auto& entry : before) {
        if (!entry.second.empty()) CHECK(after[entry.first] == entry.second);
    }

    // What changed meanwhile comes once, as it is now.
    rig.mqtt = false;
    for (const char* value : {"unlocked", "locked", "unlocked", "locked"}) {
        rig.panel.change(9, 0, "lock", value, rig.now);
        rig.run(1000);
    }
    size_t from = rig.log.size();
    rig.publisher.reset();
    rig.mqtt = true;
    rig.run(5000);
    for (; from < rig.log.size(); ++from) {
        CHECK(!has(rig.log[from].payload, "\"unlocked\""));
    }
    CHECK(has(rig.topic("zwave/009/state"), "\"locked\""));

    // On, off and on again between two messages stay three messages.
    const size_t published = rig.log.size();
    rig.panel.change(5, 0, "on", "1", rig.now);
    rig.panel.change(5, 0, "on", "0", rig.now);
    rig.panel.change(5, 0, "on", "1", rig.now);
    rig.run(300);
    CHECK(rig.log.size() == published + 3);
    CHECK(has(rig.log[published].payload, "true") &&
          has(rig.log[published + 1].payload, "false") &&
          has(rig.log[published + 2].payload, "true"));
}

static void testDamagedRecords() {
    Rig rig;
    rig.panel.loseRecords = 3;
    rig.start();
    CHECK(has(rig.topic("zwave/status"), "\"nodes\":[5,6,9,14,20,30]"));
    const string cut = "ZWB1 t=st n=9 c=0 p=lock val=unlocked src=rep *0000";
    CHECK(rig.service.handleLine(cut.data(), cut.size(), rig.now));
    CHECK(rig.service.damagedCount() == 1);
    CHECK(has(rig.topic("zwave/009/state"), "\"value\":\"locked\""));
    const string other = "debug_lock_state unlocked";
    CHECK(!rig.service.handleLine(other.data(), other.size(), rig.now));
    rig.run(61000);
    CHECK(has(rig.topic("zwave/status"), "\"damaged_records\":1"));
}

// One device with odd values must not keep the others from being used.
static void testOddDevice() {
    const SimDevice odd[] = {
        {"dimmer", 1, "Odd", {{0, "level", "100", "rep"}}},
        {"dimmer", 1, "Odd", {{0, "level", "", "rep"}}},
        {"switch", 1, "Odd", {{300, "on", "1", "rep"}}},
        {"thermostat", 1, "Odd", {{0, "mode", "off", "rep"}},
         {"p=mode vals=off,,heat", "p=heat min=45.0 max=85.0 step=0.0"}},
        {"sensor", 1, "Odd", {{0, "open", "1", "rep"}}, {}, 1, 255},
        {"sensor", 0, "Odd%", {{0, "open", "1", "rep"}}, {}, 7},
        // These never arrive: too long, and with a space.
        {"sensor", 1, string(150, 'x'), {{0, "open", "1", "rep"}}},
        {"sensor", 1, "Odd", {{0, "open", "1", "rep"}, {0, "bat", "5 0", "rep"}}},
    };
    for (size_t index = 0; index < sizeof(odd) / sizeof(odd[0]); ++index) {
        Rig rig;
        rig.panel.devices[7] = odd[index];
        rig.link(ZwaveLink::Locked);
        rig.link(ZwaveLink::Open);
        CHECK(rig.runUntil([&rig] { return rig.available(); }, 240000));
        rig.run(10000);
        CHECK(has(rig.topic("zwave/status"), "\"available\":true"));
        CHECK(has(rig.topic("zwave/status"), "5,6,"));
        if (index < 6) {
            CHECK(rig.service.devices().incompleteListCount() == 0);
            CHECK(has(rig.topic("zwave/status"), "[5,6,7,9,14,20,30]"));
        }
        CHECK(rig.service.damagedCount() > 0);
        rig.command("other", 9, 0, "lock", "\"unlocked\"");
        rig.run(4000);
        CHECK(rig.story("other") == "sent accepted done");
    }
    Rig rig;
    rig.panel.devices[6].values[0].value = "100";
    rig.start();
    CHECK(has(rig.topic("zwave/006/state"), "\"level\":{\"value\":null"));
}

// The bridge stood still while the uptime was on its way.
static void testClock() {
    Rig rig;
    rig.panel.lateMs = 15000;
    rig.start();
    rig.panel.lateMs = 0;
    size_t before = rig.sent.size();
    rig.command("a", 5, 0, "on", "true");
    rig.command("b", 5, 0, "on", "true");
    rig.run(10000);
    CHECK(rig.story("a") == "sent failed:late");
    CHECK(rig.story("b") == "sent accepted done");
    CHECK(rig.count("zwb_hello", before) == 1);

    // A clock that stays wrong is asked for once a minute, and the regular
    // list still comes.
    rig.panel.lateMs = 15000;
    rig.panel.hello(rig.now);
    before = rig.sent.size();
    for (int index = 0; index < 130; ++index) {
        rig.command("x", 5, 0, "on", "true");
        rig.run(10000);
    }
    CHECK(rig.count("zwb_hello", before) >= 15 &&
          rig.count("zwb_hello", before) <= 22);
    CHECK(rig.lines("zwb_list 1", before) >= 2);

    // The panel restarts without a word, after it ran the command. Its answer
    // to the repeat does not mean that nothing was done.
    Rig silent;
    silent.start();
    silent.panel.loseAcks = silent.panel.loseResults = 1;
    silent.command("ran", 9, 0, "lock", "\"unlocked\"");
    silent.run(1000);
    silent.panel.restart(silent.now);
    silent.run(20000);
    CHECK(silent.ran("ran") == 1);
    CHECK(has(silent.story("ran"), "no_answer"));
}

static void testLockFirst() {
    Rig rig;
    rig.panel.devices[10] = {"lock", 1, "Back", {{0, "lock", "locked", "rep"}}};
    rig.start();
    size_t before = rig.sent.size();
    for (int index = 0; index < 32; ++index) {
        rig.command("l" + std::to_string(index), 5, 0, "on", "true");
    }
    rig.command("a", 9, 0, "lock", "\"unlocked\"");
    rig.command("b", 10, 0, "lock", "\"unlocked\"");
    rig.command("c", 9, 0, "lock", "\"locked\"");
    rig.run(4500);
    CHECK(rig.count("zwb_set", before) >= 4);
    const char* const expected[] = {" 9 0 lock unlocked ", " 10 0 lock unlocked ",
                                    " 9 0 lock locked ", " 5 0 on 1 "};
    for (size_t index = 0; index < 4; ++index) {
        CHECK(has(rig.sent[before + index].line, expected[index]));
    }
    // They took the place of the last lights.
    CHECK(rig.story("l31") == "failed:busy" && rig.story("l29") == "failed:busy" &&
          rig.story("l28") == "");
    CHECK(rig.story("l0") == "sent accepted done");
    rig.run(60000);
    CHECK(rig.story("c") == "sent accepted done");
}

// Reads get their turn in a steady stream of commands.
static void testReadsUnderLoad() {
    Rig rig;
    rig.start();
    const uint32_t lists = rig.service.devices().listCount();
    for (int index = 0; index < 2400; ++index) {
        rig.command("s", 5, 0, "on", index % 2 == 0 ? "true" : "false");
        rig.run(500);
    }
    CHECK(rig.service.devices().listCount() > lists);
}

static void testPing() {
    Rig rig;
    rig.panel.build = 20011;
    rig.panel.devices[14].present = true;
    rig.start();
    const auto pingNode = [&rig](int node) { rig.ping("x", node); };

    // Silence: one poll, one get about five seconds later, and that is all.
    size_t before = rig.sent.size();
    for (int index = 0; index < 48; ++index) {
        rig.ping("a" + std::to_string(index), 5);
        rig.run(100);
    }
    CHECK(rig.sent.size() == before + 1);
    rig.run(60000);
    CHECK(rig.sent.size() == before + 2);
    CHECK(rig.sent[before].line == "zwb_poll 5" &&
          rig.sent[before + 1].line == "zwb_get 5");
    const uint32_t gap = rig.sent[before + 1].at - rig.sent[before].at;
    CHECK(gap >= 5000 && gap < 5100);
    CHECK(rig.topic("zwave/005/availability") == "online");
    // What the get read is no answer.
    CHECK(rig.pingStory("a0") == "sent unknown");
    for (int index = 1; index < 48; ++index) {
        CHECK(rig.pingStory("a" + std::to_string(index)) == "failed:busy");
    }

    // A device that was marked as failed answers: no get.
    CHECK(rig.topic("zwave/014/availability") == "offline");
    before = rig.sent.size();
    rig.ping("b", 14);
    rig.run(4000);
    CHECK(rig.pingStory("b") == "sent answered");
    rig.ping("c", 14);
    CHECK(rig.topic("zwave/014/availability") == "online");
    rig.run(2000);
    CHECK(rig.pingStory("c") == "failed:busy");
    CHECK(rig.sent.size() == before + 1);
    // Later it may be asked again.
    pingNode(14);
    rig.run(20000);
    CHECK(rig.lines("zwb_poll 14", before) == 2 &&
          rig.sent.size() == before + 2);

    before = rig.sent.size();
    rig.log.clear();
    for (const char* json :
         {"", "5", "{}", "{\"node\":7}", "{\"node\":0}", "{\"node\":233}",
          "{\"node\":-5}", "{\"node\":5.5}", "{\"node\":\"5\"}",
          "{\"node\":261}", "{\"node\":5,\"node\":5}",
          "{\"node\":5,\"channel\":0}",
          "{\"node\":5,\"property\":\"ping\"}", "{\"node\":5,\"value\":1}",
          "{\"node\":5,\"request_id\":\"a b\"}",
          "{\"Node\":5}", "{\"node\":5} x",
          "{\"node\":5", "{\"node\":null}", "{\"node\":4294967301}",
          "{\"node\":5,}", "[{\"node\":5}]"}) {
        rig.pingText(json);
    }
    rig.pingText("{\"node\":5" + string(300, ' ') + "}");
    rig.run(20000);
    CHECK(rig.sent.size() == before);
    // One answer each, but none for the empty message.
    CHECK(rig.log.size() == 22);
    for (const Rig::Published& entry : rig.log) {
        CHECK(entry.topic == "zwave/ping_status");
        CHECK(has(entry.payload, "\"status\":\"failed\",\"reason\":\"invalid\"")
                  ? has(entry.payload, "{\"request_id\":\"\",\"node\":0,")
                  : has(entry.payload, "\"reason\":\"node\""));
    }

    // Between the pages of a list. The list still ends, and removes nothing.
    const uint32_t lists = rig.service.devices().listCount();
    CHECK(rig.runUntil([&] { return rig.count("zwb_list", before) == 1; },
                       620000));
    pingNode(5);
    pingNode(30);
    CHECK(rig.runUntil(
        [&] { return rig.service.devices().listCount() == lists + 1; }, 60000));
    CHECK(rig.service.devices().completeListsInRow() >= 2);
    rig.run(20000);
    CHECK(rig.lines("zwb_poll 5", before) == 1 &&
          rig.lines("zwb_poll 30", before) == 1);
    CHECK(rig.lines("zwb_get 5", before) <= 1 &&
          rig.lines("zwb_get 30", before) <= 1);

    // Everyone at once, without end: commands go first, and the lists go on.
    before = rig.sent.size();
    const uint32_t listsBefore = rig.service.devices().listCount();
    for (int second = 0; second < 1500; ++second) {
        for (const int node : {5, 6, 9, 14, 20, 30}) pingNode(node);
        if (second == 700) {
            const size_t now = rig.sent.size();
            rig.command("light", 5, 0, "on", "true");
            rig.command("door", 9, 0, "lock", "\"unlocked\"");
            rig.run(2500);
            CHECK(has(rig.sent[now].line, " 9 0 lock unlocked ") &&
                  has(rig.sent[now + 1].line, " 5 0 on 1 "));
        }
        rig.run(1000);
    }
    CHECK(rig.service.devices().listCount() >= listsBefore + 2);
    for (const int node : {5, 6, 9, 14, 20, 30}) {
        CHECK(rig.lines("zwb_poll " + std::to_string(node), before) > 10);
    }
    CHECK(rig.story("door") == "sent accepted done");
    rig.run(120000);

    // Nothing is kept for later.
    before = rig.sent.size();
    rig.busy = true;
    rig.ping("d", 5);
    rig.run(1000);
    rig.link(ZwaveLink::Locked);
    rig.ping("e", 6);
    rig.busy = false;
    rig.link(ZwaveLink::Open);
    rig.run(100);
    CHECK(!rig.available());
    rig.ping("f", 6);
    rig.run(90000);
    for (const char* id : {"d", "e", "f"}) {
        CHECK(rig.pingStory(id) == "failed:unavailable");
    }
    CHECK(rig.available());
    CHECK(rig.count("zwb_poll", before) == 0);
    // Nor does one that was lost that way stop the next.
    pingNode(5);
    rig.run(10000);
    CHECK(rig.count("zwb_poll", before) == 1);
    CHECK(rig.ids.size() == 2);

    Rig shown;
    shown.panel.control = false;
    shown.start();
    before = shown.sent.size();
    shown.ping("a", 5);
    shown.run(20000);
    CHECK(shown.sent.size() == before);
    CHECK(shown.pingStory("a") == "failed:unsupported");
}

// A panel that pings by itself, with the same message as for a command.
static void testPanelPing() {
    Rig rig;
    rig.panel.build = 20011;
    rig.panel.ping = true;
    rig.panel.devices[6].controllable = 0;
    rig.panel.devices[9].refusesAll = true;
    rig.panel.devices[30].answersPing = false;
    rig.start();
    size_t before = rig.sent.size();
    rig.ping("a", 5);
    rig.run(100);
    CHECK(rig.sent.size() == before + 1 &&
          has(rig.sent[before].line, " 5 0 ping 1 "));
    // While it runs, and for five seconds after it was sent.
    rig.ping("b", 5);
    rig.run(4800);
    CHECK(rig.pingStory("a") == "sent answered");
    rig.ping("c", 5);
    rig.run(60000);
    CHECK(rig.pingStory("b") == "failed:busy" &&
          rig.pingStory("c") == "failed:busy");
    CHECK(rig.sent.size() == before + 2 &&
          rig.sent[before + 1].line == "zwb_poll 5");

    // Every kind of device, whatever it can do. The one that comes back is
    // asked for its state once, not twice.
    CHECK(rig.topic("zwave/014/availability") == "offline");
    before = rig.sent.size();
    for (const int node : {6, 9, 14, 20, 30, 7}) {
        rig.ping("n" + std::to_string(node), node);
    }
    rig.run(200000);
    for (const int node : {6, 9, 14, 20}) {
        const string text = std::to_string(node);
        CHECK(rig.pingStory("n" + text) == "sent answered");
        CHECK(rig.lines("zwb_poll " + text, before) == 1);
    }
    CHECK(rig.topic("zwave/014/availability") == "online");
    CHECK(rig.pingStory("n30") == "sent no_answer");
    CHECK(rig.topic("zwave/030/availability") == "online");
    CHECK(rig.lines("zwb_poll 30", before) == 0);
    CHECK(rig.pingStory("n7") == "failed:node");
    CHECK(rig.count("zwb_get", before) == 0 && rig.panel.pinged.size() == 6);

    const auto outcome = [&rig](const string& id, int node) {
        rig.ping(id, node);
        rig.run(45000);
        return rig.pingStory(id);
    };
    // A refusal says nothing about whether the lock can be controlled.
    rig.panel.refusal = "prop";
    CHECK(outcome("prop", 9) == "sent failed:property");
    CHECK(has(rig.topic("zwave/009/config"), "\"controllable\":true"));
    rig.panel.refusal = "busy";
    CHECK(outcome("busy", 5) == "sent failed:busy");
    rig.panel.refusal.clear();
    rig.panel.resultWord = "fail";
    CHECK(outcome("fail", 5) == "sent failed:device");
    rig.panel.resultWord = "ok";
    rig.panel.neverAct = true;
    CHECK(outcome("never", 5) == "sent no_answer");
    rig.panel.neverAct = false;
    rig.panel.damageCommands = 2;
    CHECK(outcome("damage", 5) == "sent failed:damaged");
    rig.panel.refuseIds = 1;
    CHECK(outcome("id", 5) == "sent answered");
    rig.panel.loseAcks = 1;
    const size_t count = rig.panel.pinged.size();
    CHECK(outcome("ack", 5) == "sent answered");
    CHECK(rig.panel.pinged.size() == count + 1);

    // It is no property of zwave/set, and never shows up in its answers.
    CHECK(rig.story("a") == "" && !has(rig.topic("zwave/005/state"), "ping"));
    rig.command("set", 5, 0, "ping", "1");
    rig.run(1000);
    CHECK(rig.story("set") == "failed:property" && rig.pingStory("set") == "");

    // Not sent any more after a minute.
    before = rig.sent.size();
    rig.busy = true;
    rig.ping("late", 5);
    rig.run(61000);
    rig.busy = false;
    rig.run(20000);
    CHECK(rig.pingStory("late") == "failed:busy");
    CHECK(rig.count("ping", before) == 0);
}

// The result of a ping can't be trusted when another one to the same device
// overlaps it, so that waits for the first to end, or for the time by which the
// panel must be done.
static void testPingOverlap() {
    const auto start = [](Rig& rig) {
        rig.panel.build = 20011;
        rig.panel.ping = true;
        rig.start();
    };
    // The result comes late, after the time that other commands get.
    Rig late;
    start(late);
    late.panel.resultDelayMs = 34000;
    late.ping("a", 5);
    late.run(33000);
    late.ping("b", 5);
    late.ping("c", 6);
    late.run(2000);
    CHECK(late.pingStory("a") == "sent answered" &&
          late.pingStory("b") == "failed:busy");
    late.panel.resultDelayMs = 300;
    late.ping("d", 5);
    late.run(60000);
    CHECK(late.pingStory("d") == "sent answered" &&
          late.pingStory("c") == "sent answered");
    CHECK(late.panel.overlappingPings == 0);

    // Both acks are lost, and then the result as well; or there is none.
    for (const bool lost : {true, false}) {
        Rig rig;
        start(rig);
        rig.panel.loseAcks = lost ? 2 : 0;
        rig.panel.loseResults = lost ? 2 : 0;  // The repeat brings it again.
        rig.panel.neverAct = !lost;
        const size_t before = rig.sent.size();
        rig.ping("a", 5);
        rig.run(39000);
        CHECK(rig.pingStory("a") == "sent");
        CHECK(rig.count(" ping ", before) == (lost ? 2 : 1));
        CHECK(!lost || rig.sent[before].line == rig.sent[before + 1].line);
        CHECK(rig.panel.pinged.size() == (lost ? 1u : 0u));
        rig.ping("b", 5);
        rig.run(2000);
        CHECK(rig.pingStory("a") == "sent no_answer" &&
              rig.pingStory("b") == "failed:busy");
        rig.panel.neverAct = false;
        rig.ping("c", 5);
        rig.run(5000);
        CHECK(rig.pingStory("c") == "sent answered");
        CHECK(rig.panel.overlappingPings == 0);
        CHECK(rig.topic("zwave/005/availability") == "online");
    }

    // A break of the link ends the ping here, but not in the panel. Only a
    // restart does both.
    for (const bool restart : {false, true}) {
        Rig rig;
        start(rig);
        rig.panel.neverAct = true;
        rig.ping("a", 5);
        rig.run(1000);
        const uint32_t sentAt = rig.now;
        if (restart) rig.panel.restart(rig.now);
        rig.link(ZwaveLink::Locked);
        rig.link(ZwaveLink::Open);
        rig.panel.neverAct = false;
        rig.run(100);
        CHECK(rig.pingStory("a") == "sent failed:unavailable");
        CHECK(rig.runUntil([&rig] { return rig.available(); }, 38000));
        rig.ping("b", 5);
        rig.ping("other", 6);
        rig.run(1000);
        CHECK(rig.pingStory("b") == (restart ? "sent answered" : "failed:busy"));
        CHECK(rig.now - sentAt < 38000);
        rig.run(40000);
        rig.ping("c", 5);
        rig.run(20000);
        CHECK(rig.pingStory("c") == "sent answered" &&
              rig.pingStory("other") == "sent answered");
        CHECK(rig.panel.overlappingPings == 0);
    }
}

// One end for each ping, whatever happens to the panel or the link.
static void testPingEnds() {
    for (const bool panelPing : {false, true}) {
        for (int event = 0; event < 4; ++event) {
            Rig rig;
            rig.panel.ping = panelPing;
            rig.panel.devices[5].answersPing = false;
            rig.start();
            rig.ping("sent", 5);
            rig.run(1000);
            rig.busy = true;
            rig.ping("waiting", 6);
            rig.run(100);
            if (event == 0) {
                rig.panel.restart(rig.now);
                rig.panel.hello(rig.now + 50);
                rig.run(200);
            } else if (event == 1) {
                // Only the next list tells, and it answers for a new panel.
                rig.panel.restart(rig.now);
                rig.panel.ping = !panelPing;
                rig.busy = false;
                rig.run(700000);
            } else {
                rig.link(event == 2 ? ZwaveLink::Locked : ZwaveLink::Off);
                ZwavePublisher::Message message;
                while (rig.publisher.nextFarewell(rig.service, message)) {
                    rig.record(message);
                    rig.publisher.published(rig.service, rig.now);
                }
            }
            const string sent = rig.pingStory("sent");
            const string waiting = rig.pingStory("waiting");
            if (event != 1) {
                const string reason =
                    event == 0 ? "failed:restart" : "failed:unavailable";
                CHECK(sent == "sent " + reason && waiting == reason);
            } else {
                CHECK(has(sent, panelPing ? "sent no_answer" : "sent unknown"));
                CHECK(!waiting.empty());
            }
            const size_t before = rig.sent.size();
            rig.busy = false;
            rig.link(ZwaveLink::Open);
            rig.run(60000);
            CHECK(rig.pingStory("sent") == sent &&
                  rig.pingStory("waiting") == waiting);
            CHECK(rig.count(" ping ", before) == 0 &&
                  rig.count("zwb_poll", before) == 0);
            rig.ping("next", 6);
            rig.run(20000);
            CHECK(rig.pingStory("next") == (rig.panel.ping ? "sent answered"
                                                           : "sent unknown"));
        }
    }
    Rig gone;
    gone.start();
    gone.busy = true;
    gone.ping("gone", 5);
    gone.panel.remove(5, gone.now);
    gone.run(1000);
    gone.busy = false;
    gone.run(10000);
    CHECK(gone.pingStory("gone") == "failed:node");
}

// Far more pings than fit, to devices that don't answer.
static void testPingFlood() {
    for (const bool panelPing : {false, true}) {
        Rig rig;
        rig.panel.ping = panelPing;
        for (auto& device : rig.panel.devices) device.second.answersPing = false;
        rig.start();
        for (int index = 0; index < 300; ++index) {
            rig.ping("x", index % 40);
        }
        rig.run(1500);
        const size_t before = rig.sent.size();
        for (int index = 0; index < 20; ++index) {
            rig.command("l" + std::to_string(index), 5, 0, "on",
                        index % 2 == 0 ? "true" : "false");
            for (int node = 1; node < 40; ++node) rig.ping("x", node);
        }
        rig.command("door", 9, 0, "lock", "\"unlocked\"");
        rig.run(1200);
        CHECK(has(rig.at(before), " 9 0 lock unlocked "));
        for (int second = 0; second < 40; ++second) {
            for (int node = 1; node < 40; ++node) rig.ping("x", node);
            rig.run(1000);
        }
        CHECK(rig.story("door") == "sent accepted done");
        for (int index = 0; index < 20; ++index) {
            CHECK(rig.story("l" + std::to_string(index)) ==
                  "sent accepted done");
            CHECK(has(rig.at(before + 1 + index), " 5 0 on "));
        }
        CHECK(rig.panel.operated == 21 && rig.panel.overlappingPings == 0);
        // The panel has one at a time.
        uint32_t last = 0;
        for (const Rig::Sent& sent : rig.sent) {
            if (!has(sent.line, " ping ")) continue;
            CHECK(last == 0 || sent.at - last >= 10000);
            last = sent.at;
        }
        CHECK((last != 0) == panelPing);
        rig.run(100000);
        rig.log.clear();
        rig.ping("end", 6);
        rig.run(20000);
        CHECK(rig.pingStory("end") ==
              (panelPing ? "sent no_answer" : "sent unknown"));
    }
}

static void testPingDetails() {
    // A record without a number is only read from the panel, as for someone
    // who types zwb_get meanwhile.
    for (const bool pushed : {false, true}) {
        Rig rig;
        rig.start();
        rig.ping("a", 5);
        rig.run(1000);
        if (pushed) {
            rig.panel.change(5, 0, "on", "0", rig.now);
        } else {
            rig.panel.say(rig.now, simRecord("t=st n=5 c=0 p=on val=1 src=rep"));
        }
        rig.run(10000);
        CHECK(rig.pingStory("a") ==
              (pushed ? "sent answered" : "sent unknown"));
    }

    // The poll that brought a device back is not followed by another.
    Rig back;
    back.panel.build = 20011;
    back.panel.devices[14].present = true;
    back.start();
    back.ping("a", 14);
    back.run(130000);
    CHECK(back.topic("zwave/014/availability") == "online");
    CHECK(back.count("zwb_poll") == 1);

    // Nothing was heard about the first copy, and the repeat was too late.
    Rig late;
    late.panel.ping = true;
    late.panel.loseAcks = 2;
    late.panel.neverAct = true;
    late.start();
    late.ping("a", 5);
    CHECK(late.runUntil([&late] { return late.count(" ping ") == 2; }, 9000));
    late.run(500);
    late.panel.say(late.now, simRecord("t=ack id=" +
                                       simSplit(late.sent.back().line)[1] +
                                       " r=no e=late"));
    late.run(1000);
    CHECK(late.pingStory("a") == "sent failed:late");
}

// Nothing else may leave a ping waiting for a read that isn't going to be sent.
static void testPingWithoutReads() {
    for (const bool panelPing : {false, true}) {
        // Twice no answer to a hello that was only meant to set the clock:
        // the next one is repeated with long breaks, and then given up.
        Rig rig;
        rig.panel.ping = panelPing;
        rig.start();
        rig.panel.stock = true;
        rig.panel.say(rig.now, simRecord("t=ack id=9 r=no e=late"));
        rig.run(20000);
        CHECK(rig.count("zwb_hello") == 2);
        rig.panel.stock = false;
        const size_t before = rig.sent.size();
        CHECK(rig.runUntil(
            [&] {
                if (rig.sent.size() > before &&
                    rig.sent.back().line == "zwb_hello") {
                    rig.panel.output.clear();
                }
                return rig.count("zwb_hello", before) == 1;
            },
            700000));
        rig.panel.output.clear();
        CHECK(rig.available());
        rig.run(5000);
        rig.pingHeldLongest = 0;
        for (const int node : {5, 6, 5}) {
            const string id = "h" + std::to_string(rig.now);
            rig.ping(id, node);
            rig.run(6000);
            CHECK(rig.pingStory(id) ==
                  (panelPing ? "sent answered" : "sent unknown"));
        }
        CHECK(rig.count("zwb_hello", before) == 1);
        CHECK(rig.pingHeldLongest < 7000);

        // The caller has no time for reads, and doesn't say so.
        Rig held;
        held.panel.ping = true;
        held.start();
        held.noReads = true;
        held.ping("a", 5);
        held.run(6000);
        for (const int node : {6, 20}) {
            const string id = "n" + std::to_string(node);
            held.ping(id, node);
            held.run(25000);
            CHECK(held.pingStory(id) == "sent answered");
        }

        // The panel has been behind for so long that its clock is not known.
        Rig old;
        old.panel.ping = panelPing;
        old.start();
        for (int minute = 0; minute < 35; ++minute) {
            old.panel.say(old.now, "UI TIMER lag 3");
            old.run(59000);
        }
        old.ping("a", 5);
        old.run(7000);
        CHECK(old.pingStory("a") ==
              (panelPing ? "failed:unavailable" : "sent unknown"));
    }
}

static void testComesBack() {
    Rig rig;
    rig.panel.build = 20011;
    const auto mark = [&rig](int node, int ok) {
        rig.panel.devices[node].ok = ok;
        rig.panel.announce(node, rig.now);
    };
    rig.start();
    CHECK(rig.count("zwb_poll") == 0);
    size_t before = rig.sent.size();
    mark(14, 1);
    rig.run(60000);
    CHECK(rig.sent.size() == before + 1 &&
          rig.sent[before].line == "zwb_poll 14");
    // Going away is no reason.
    mark(14, 0);
    rig.run(70000);
    CHECK(rig.sent.size() == before + 1);

    // Coming and going: at most one a minute, and one after the last time.
    before = rig.sent.size();
    for (int index = 0; index < 60; ++index) {
        mark(14, 1);
        rig.run(5000);
        mark(14, 0);
        rig.run(5000);
    }
    mark(14, 1);
    rig.run(70000);
    const int polls = rig.lines("zwb_poll 14", before);
    CHECK(polls >= 8 && polls <= 12);
    uint32_t last = 0;
    for (size_t index = before; index < rig.sent.size(); ++index) {
        if (rig.sent[index].line != "zwb_poll 14") continue;
        CHECK(last == 0 || rig.sent[index].at - last >= 60000);
        last = rig.sent[index].at;
    }
    before = rig.sent.size();
    rig.run(300000);
    CHECK(rig.lines("zwb_poll 14", before) == 0);

    // Only a regular list shows it, as when the pushed record was lost.
    rig.panel.devices[5].ok = 0;
    rig.run(620000);
    CHECK(rig.topic("zwave/005/availability") == "offline");
    before = rig.sent.size();
    rig.panel.devices[5].ok = 1;
    rig.run(660000);
    CHECK(rig.lines("zwb_poll 5", before) == 1);

    // The first list after a panel restart is no such change.
    mark(6, 0);
    rig.run(70000);
    before = rig.sent.size();
    rig.panel.restart(rig.now);
    rig.panel.devices[6].ok = 1;
    rig.panel.hello(rig.now + 50);
    rig.run(120000);
    CHECK(rig.topic("zwave/006/availability") == "online");
    CHECK(rig.count("zwb_poll", before) == 0);
}

// The panel decides what it does with a device it has marked as failed.
static void testFailedDevice() {
    for (const int build : {20010, 20011}) {
        for (const bool present : {false, true}) {
            Rig rig;
            rig.panel.build = build;
            rig.panel.devices[5].ok = 0;
            rig.panel.devices[5].present = present;
            rig.start();
            CHECK(rig.topic("zwave/005/availability") == "offline");
            rig.command("a", 5, 0, "on", "true");
            rig.run(30000);
            CHECK(rig.count("zwb_set") == 1);
            CHECK(rig.story("a") == (build == 20010 ? "sent failed:dead"
                                     : present ? "sent accepted done"
                                               : "sent accepted no_answer"));
            const bool back = build == 20011 && present;
            CHECK(rig.topic("zwave/005/availability") ==
                  (back ? "online" : "offline"));
            CHECK(has(rig.topic("zwave/005/config"), "\"controllable\":true"));
        }
    }
}

static void testRefusedLock() {
    Rig rig;
    SimDevice& lock = rig.panel.devices[9];
    lock.security = "none";
    lock.refusesAll = true;
    rig.panel.devices[10] = {"lock", 1, "Back", {{0, "lock", "locked", "rep"}}};
    rig.start();
    const auto controllable = [&rig](const string& node) {
        return has(rig.topic("zwave/" + node + "/config"),
                   "\"controllable\":true");
    };
    CHECK(controllable("009"));
    const auto unlock = [&rig](const string& id) {
        const size_t before = rig.sent.size();
        rig.command(id, 9, 0, "lock", "\"unlocked\"");
        rig.run(10000);
        return rig.count("zwb_set", before);
    };
    // Any other refusal is about the moment only.
    rig.panel.refusal = "busy";
    CHECK(unlock("busy") == 1 && controllable("009"));
    rig.panel.refusal.clear();
    CHECK(unlock("a") == 1 && rig.story("a") == "sent failed:property");
    CHECK(!controllable("009") && controllable("010"));
    CHECK(unlock("b") == 0 && rig.story("b") == "failed:not_controllable");

    // It stays that way through lists, a new name, a record without its
    // security and a new unlock of the console.
    rig.run(1300000);
    lock.name = "Shed";
    rig.panel.announce(9, rig.now);
    lock.security = "odd";
    rig.panel.announce(9, rig.now + 1000);
    rig.run(3000);
    CHECK(has(rig.topic("zwave/009/config"), "Shed") && !controllable("009"));
    lock.security = "none";
    rig.panel.announce(9, rig.now);
    rig.link(ZwaveLink::Locked);
    rig.run(1000);
    rig.start();
    CHECK(!controllable("009"));

    // Added again with encryption.
    lock.security = "s2a";
    lock.refusesAll = false;
    rig.panel.announce(9, rig.now);
    rig.run(1000);
    CHECK(controllable("009"));
    CHECK(unlock("c") == 1 && rig.story("c") == "sent accepted done");

    // A panel restart forgets it, and so does another kind of device.
    for (const bool restart : {true, false}) {
        lock.security = "none";
        lock.refusesAll = true;
        rig.panel.announce(9, rig.now);
        rig.run(1000);
        CHECK(controllable("009"));
        unlock(restart ? "d" : "e");
        CHECK(!controllable("009"));
        if (restart) {
            rig.panel.restart(rig.now);
            rig.panel.hello(rig.now + 100);
            rig.run(60000);
        } else {
            lock.kind = "switch";
            lock.values = {{0, "on", "0", "rep"}};
            rig.panel.announce(9, rig.now);
            rig.run(20000);
        }
        CHECK(controllable("009"));
    }

    // Only for locks.
    rig.panel.refusal = "prop";
    rig.command("f", 5, 0, "on", "true");
    rig.run(5000);
    CHECK(rig.story("f") == "sent failed:property" && controllable("005"));
}

static void testWrap() {
    // The ids pass their end, and the clock passes its own.
    Rig rig(59997, UINT32_MAX - 30000);
    rig.start();
    for (int index = 0; index < 4; ++index) {
        rig.command("w" + std::to_string(index), 5, 0, "on",
                    index % 2 == 0 ? "true" : "false");
    }
    rig.run(8000);
    for (int index = 0; index < 4; ++index) {
        CHECK(rig.story("w" + std::to_string(index)) == "sent accepted done");
    }
    CHECK(rig.count("zwb_set 59998 ") == 1 && rig.count("zwb_set 59999 ") == 1 &&
          rig.count("zwb_set 1 ") == 1 && rig.count("zwb_set 2 ") == 1);

    // Both halves of the clock, and breaks longer than half its range: no
    // deadline from before may look like one that is still to come.
    for (const uint32_t start : {INT32_MAX - 30000u, UINT32_MAX - 30000u}) {
        Rig across(100, start);
        across.start();
        across.run(1300000);
        CHECK(across.service.devices().listCount() == 3);
        across.command("a", 9, 0, "lock", "\"unlocked\"");
        across.run(3000);
        CHECK(across.story("a") == "sent accepted done");
    }
    for (const uint32_t days : {20u, 26u, 48u}) {
        for (const bool stock : {false, true}) {
            Rig idle;
            idle.panel.stock = stock;
            if (stock) {
                idle.link(ZwaveLink::Open);
                idle.run(120000);
                CHECK(idle.service.support() == ZwaveSupport::No);
            } else {
                idle.start();
            }
            idle.link(ZwaveLink::Off);
            idle.run(1000);
            const uint32_t gap = days * 86400000u;
            idle.now += gap;
            idle.nextPublish = idle.now;
            idle.panel.stock = false;
            idle.run(1000);
            idle.start();
            idle.command("a", 9, 0, "lock", "\"unlocked\"");
            idle.run(3000);
            CHECK(idle.story("a") == "sent accepted done");
            const uint32_t lists = idle.service.devices().listCount();
            idle.run(620000);
            CHECK(idle.service.devices().listCount() == lists + 1);
        }
    }
}

// Random faults for a long time. Whatever happens, every command ends once.
static void testChaos() {
    int commandsRun = 0;
    int pingsAnswered = 0;
    for (unsigned seed = 1; seed <= 12; ++seed) {
        srand(seed);
        Rig rig(seed * 977);
        rig.panel.ping = seed % 2 == 0;
        rig.panel.build = seed % 4 < 2 ? 20010 : 20011;
        rig.start();
        int commands = 0;
        int pings = 0;
        for (int turn = 0; turn < 400; ++turn) {
            switch (rand() % 22) {
                case 0: rig.panel.loseAcks = rand() % 3; break;
                case 1: rig.panel.loseResults = rand() % 3; break;
                case 2: rig.panel.damageCommands = rand() % 3; break;
                case 3: rig.panel.loseRecords = rand() % 3; break;
                case 4: rig.panel.refuseIds = rand() % 2; break;
                case 5: rig.busy = rand() % 3 == 0; break;
                case 6:
                    if (rand() % 4 == 0) {
                        rig.panel.restart(rig.now);
                        // Or without a word.
                        if (rand() % 2 == 0) rig.panel.hello(rig.now + 50);
                    }
                    break;
                case 7:
                    if (rand() % 6 == 0) {
                        rig.link(rand() % 2 == 0 ? ZwaveLink::Off
                                                 : ZwaveLink::Locked);
                        rig.run(500);
                        rig.link(ZwaveLink::Open);
                    }
                    break;
                case 8:
                    rig.mqtt = !rig.mqtt;
                    if (rig.mqtt) rig.publisher.reset();
                    break;
                case 9:
                    // A device goes, comes back, or becomes another.
                    if (rig.panel.devices.count(14) != 0 && rand() % 2 == 0) {
                        rig.panel.remove(14, rig.now);
                        break;
                    }
                    rig.panel.devices[14] = {
                        rand() % 2 == 0 ? "sensor" : "lock", 1, "Window",
                        {{0, "bat", "50", "rep"}}};
                    rig.panel.announce(14, rig.now);
                    break;
                case 10:
                    rig.panel.answerDamageTwice = rand() % 2 == 0;
                    break;
                case 17: case 18: case 19: {
                    static const int nodes[] = {5, 9, 14, 20, 7};
                    rig.ping("p" + std::to_string(pings++), nodes[rand() % 5]);
                    break;
                }
                case 20: {
                    // Kept apart from the others: 20010 refuses what is away.
                    SimDevice& box = rig.panel.devices[20];
                    box.answersPing = rand() % 2 == 0;
                    box.present = rand() % 2 == 0;
                    box.ok = rand() % 2;
                    rig.panel.announce(20, rig.now);
                    break;
                }
                case 21:
                    // Each stops the reads for a minute.
                    if (rand() % 6 == 0) {
                        rig.panel.say(rig.now, "UI TIMER lag 3");
                    }
                    break;
                case 11: case 12:
                    rig.command("c" + std::to_string(commands++), 5, 0, "on",
                                rand() % 2 == 0 ? "true" : "false");
                    break;
                default:
                    rig.command("c" + std::to_string(commands++), 9, 0, "lock",
                                rand() % 2 == 0 ? "\"locked\""
                                                : "\"unlocked\"");
                    break;
            }
            rig.run(static_cast<uint32_t>(rand() % 3000));
        }
        rig.mqtt = true;
        rig.busy = false;
        rig.panel.loseAcks = rig.panel.loseResults = 0;
        rig.panel.damageCommands = rig.panel.loseRecords = 0;
        rig.run(1300000);  // Two regular lists.
        uint32_t lost = 0;
        for (int index = 0; index < pings; ++index) {
            const string id = "p" + std::to_string(index);
            const string story = rig.pingStory(id);
            int ends = 0;
            for (const char* word :
                 {"answered", "failed", "no_answer", "unknown"}) {
                if (has(story, word)) ++ends;
            }
            CHECK(ends <= 1 && rig.story(id).empty());
            if (ends == 0) ++lost;
            pingsAnswered += has(story, "answered");
        }
        // Only pings can be lost, when the broker is away for long.
        CHECK(rig.service.control().droppedCount() == lost && lost < 10);
        for (int index = 0; index < commands; ++index) {
            const string story = rig.story("c" + std::to_string(index));
            int ends = 0;
            for (const char* word : {"done", "failed", "no_answer", "expired"}) {
                if (has(story, word)) ++ends;
            }
            CHECK(ends == 1);
            // Back in the queue for a new id when the link closed.
            bool again = false;
            for (const string& used : rig.ids["c" + std::to_string(index)]) {
                again |= rig.panel.duplicates.count(used) != 0;
            }
            CHECK(again || !has(story, "sent failed:un"));
            const int ran = rig.ran("c" + std::to_string(index));
            CHECK(ran <= 1);
            CHECK(ran == 1 || !has(story, "done"));
            CHECK(ran == 0 || (!has(story, "failed") && !has(story, "expired")));
            commandsRun += ran;
        }
        CHECK(rig.available() && rig.panel.overlappingPings == 0);
        CHECK(rig.pingHeldLongest < 25000);
        for (const auto& device : rig.panel.devices) {
            char topic[32];
            snprintf(topic, sizeof(topic), "zwave/%03d/state", device.first);
            CHECK(!rig.topic(topic).empty());
        }
        const bool there = rig.panel.devices.count(14) != 0;
        CHECK(rig.topic("zwave/014/config").empty() != there);
        CHECK(!there || has(rig.topic("zwave/014/config"),
                            "\"" + rig.panel.devices[14].kind + "\""));
        CHECK(has(rig.topic("zwave/005/state"),
                  rig.panel.devices[5].values[0].value == "1" ? "true"
                                                              : "false"));
    }
    CHECK(commandsRun > 500 && pingsAnswered > 50);
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    payloads = fopen("payloads.txt", "w");
    const struct {
        const char* name;
        void (*run)();
    } tests[] = {
        {"start and lists", testStart}, {"status only", testStatusOnly},
        {"stock panel", testStock},
        {"restart in list", testListRestart}, {"re-lock", testRelock},
        {"command", testCommand}, {"refused messages", testRefused},
        {"lost ack", testLostAck}, {"lost result", testLostResult},
        {"panel refusals", testRefusals}, {"damaged command", testDamaged},
        {"duplicate id", testDuplicate}, {"result first", testResultFirst},
        {"restart in command", testCommandRestart}, {"burst", testBurst},
        {"expiry", testExpiry}, {"listen-only", testListenOnly},
        {"removal", testRemoval}, {"relay pause", testRelayPause},
        {"memory", testMemory}, {"reconnect", testReconnect},
        {"damaged records", testDamagedRecords},
        {"odd device", testOddDevice}, {"clock", testClock},
        {"lock first", testLockFirst},
        {"reads under load", testReadsUnderLoad}, {"ping", testPing},
        {"panel ping", testPanelPing}, {"ping overlap", testPingOverlap},
        {"ping ends", testPingEnds},
        {"ping flood", testPingFlood}, {"ping details", testPingDetails},
        {"ping without reads", testPingWithoutReads},
        {"comes back", testComesBack},
        {"failed device", testFailedDevice},
        {"refused lock", testRefusedLock}, {"wrap", testWrap},
        {"chaos", testChaos},
    };
    for (const auto& test : tests) {
        const int before = failures;
        test.run();
        printf("%s %s\n", failures == before ? "ok    " : "FAILED", test.name);
    }
    fclose(payloads);
    printf("%d checks, %d failures\n", checks, failures);
    printf("service %zu, commands %zu, publisher %zu bytes\n",
           sizeof(ZwaveService), ZwaveControl::storageSize(),
           sizeof(ZwavePublisher));
    return failures == 0 ? 0 : 1;
}
