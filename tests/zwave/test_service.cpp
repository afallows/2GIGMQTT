// Host test of ZwaveService, ZwaveControl and ZwavePublisher together, against
// a simulated panel. run_tests.py builds and runs it, and checks that every
// payload it published is valid JSON. All devices are made up.

#include <string.h>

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
    bool mqtt = true;
    struct Sent {
        uint32_t at;
        string line;
    };
    std::vector<Sent> sent;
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
        }
        service.loop(now);
        if (service.link() == ZwaveLink::Open && !busy &&
            now - lastCommand >= 1000) {
            const char* line = service.nextCommand(now);
            if (line == nullptr && now - lastCommand >= 5000) {
                line = service.nextRead(now);
            }
            if (line != nullptr) {
                sent.push_back({now, line});
                service.sent(now);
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
    void command(const string& id, int node, int channel,
                 const string& property, const string& value) {
        request("{\"node\":" + std::to_string(node) +
                ",\"channel\":" + std::to_string(channel) + ",\"property\":\"" +
                property + "\",\"value\":" + value + ",\"request_id\":\"" + id +
                "\"}");
    }
    // All statuses of a request, such as "sent accepted done".
    string story(const string& id) const {
        string found;
        for (const Published& entry : log) {
            if (entry.topic != "zwave/command_status" ||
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
    // Exactly this line.
    int lines(const string& line, size_t from = 0) const {
        int total = 0;
        for (size_t index = from; index < sent.size(); ++index) {
            if (sent[index].line == line) ++total;
        }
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
        rig.run(2000);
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
    for (const char* topic : {"zwave/020/config", "zwave/020/state",
                              "zwave/020/availability", "zwave/020/1/state",
                              "zwave/020/2/state"}) {
        CHECK(second.topic(topic).empty());
    }
    CHECK(has(second.topic("zwave/005/config"), "\"kind\":\"lock\""));
    CHECK(has(second.topic("zwave/005/state"), "\"lock\""));
    CHECK(second.publisher.takeMemoryChange());
    CHECK(second.publisher.saveMemory(memory) == 15);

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
}

// Random faults for a long time. Whatever happens, every command ends once.
static void testChaos() {
    for (unsigned seed = 1; seed <= 12; ++seed) {
        srand(seed);
        Rig rig(seed * 977);
        rig.start();
        int commands = 0;
        for (int turn = 0; turn < 400; ++turn) {
            switch (rand() % 15) {
                case 0: rig.panel.loseAcks = rand() % 3; break;
                case 1: rig.panel.loseResults = rand() % 3; break;
                case 2: rig.panel.damageCommands = rand() % 3; break;
                case 3: rig.panel.loseRecords = rand() % 3; break;
                case 4: rig.panel.refuseIds = rand() % 2; break;
                case 5: rig.busy = rand() % 3 == 0; break;
                case 6:
                    if (rand() % 4 == 0) {
                        rig.panel.restart(rig.now);
                        rig.panel.hello(rig.now + 50);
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
                default:
                    rig.command("c" + std::to_string(commands++),
                                rand() % 2 == 0 ? 5 : 9, 0,
                                "on", rand() % 2 == 0 ? "true" : "false");
                    break;
            }
            rig.run(static_cast<uint32_t>(rand() % 3000));
        }
        rig.mqtt = true;
        rig.busy = false;
        rig.panel.loseAcks = rig.panel.loseResults = 0;
        rig.panel.damageCommands = rig.panel.loseRecords = 0;
        rig.run(1300000);  // Two regular lists.
        CHECK(rig.service.control().droppedCount() == 0);
        for (int index = 0; index < commands; ++index) {
            const string story = rig.story("c" + std::to_string(index));
            int ends = 0;
            for (const char* word : {"done", "failed", "no_answer", "expired"}) {
                if (has(story, word)) ++ends;
            }
            CHECK(ends == 1);
            CHECK(!has(story, "sent failed:un"));
        }
        CHECK(rig.available());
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
}

int main() {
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
        {"damaged records", testDamagedRecords}, {"wrap", testWrap},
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
