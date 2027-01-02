#pragma once

// A made-up panel for the host tests. It answers the zwb_ commands of the
// interface, or none of them when it is a stock panel, and can be told to lose
// or damage things.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include <deque>
#include <map>
#include <string>
#include <vector>

// Written apart from zwaveCrc16(), so that neither hides a fault of the other.
inline uint16_t simCrc(const std::string& text) {
    uint32_t crc = 0xFFFF;
    for (const unsigned char character : text) {
        uint32_t x = (crc >> 8) ^ character;
        x ^= x >> 4;
        crc = ((crc << 8) ^ (x << 12) ^ (x << 5) ^ x) & 0xFFFF;
    }
    return static_cast<uint16_t>(crc);
}

inline std::string simRecord(const std::string& body) {
    const std::string text = "ZWB1 " + body;
    char checksum[8];
    snprintf(checksum, sizeof(checksum), " *%04X", simCrc(text));
    return text + checksum;
}

inline std::vector<std::string> simSplit(const std::string& text) {
    std::vector<std::string> words;
    size_t start = 0;
    while (start < text.size()) {
        const size_t end = text.find(' ', start);
        if (end != start) words.push_back(text.substr(start, end - start));
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return words;
}

struct SimValue {
    int channel;
    std::string property;
    std::string value;
    std::string source;
};

struct SimDevice {
    std::string kind;
    int channels = 1;
    std::string name;
    std::vector<SimValue> values;
    std::vector<std::string> capabilities;  // From "p=" on.
    int ok = 1;
    int zone = 0;
    int controllable = 1;
    std::string security = "s2a";
    bool refusesAll = false;  // A lock without encryption: no ctl, and e=prop.
    bool present = false;     // Answers a poll, and a command while ok=0.
    bool answersPing = true;
};

class SimPanel {
  public:
    bool stock = false;
    bool locked = false;
    bool control = true;
    int build = 20010;  // From 20011 it also tries devices with ok=0.
    bool ping = false;  // Knows the property ping.
    std::vector<int> pinged;
    std::map<int, uint32_t> pingEnds;  // Of the last one for each node.
    int overlappingPings = 0;
    uint32_t boot = 37;
    uint32_t startedMs = 0;
    size_t pageLength = 300;  // Short, to get several pages.
    std::map<int, SimDevice> devices;

    // Faults, each counted down by one for every time it happens.
    int loseAcks = 0;
    int loseResults = 0;
    int damageCommands = 0;
    int refuseIds = 0;  // Answer e=dup.
    std::map<std::string, int> duplicates;  // By command id.
    int loseRecords = 0;
    bool resultFirst = false;
    bool neverAct = false;  // ack, but no res.
    std::string resultWord = "ok";
    std::string refusal;  // Answer every zwb_set with this reason.
    uint32_t resultDelayMs = 300;

    bool answerDamageTwice = false;
    uint32_t lateMs = 0;  // Its clock in hello and end is this far behind.

    int operated = 0;  // How often a device was really switched.
    std::map<std::string, int> ran;  // The same by command id.
    std::vector<std::string> received;
    std::vector<int> polled;

    struct Output {
        uint32_t at;
        std::string line;
    };
    std::deque<Output> output;

    uint32_t uptime(uint32_t now) const { return (now - startedMs) / 1000; }

    void restart(uint32_t now) {
        ++boot;
        startedMs = now;
        push_ = false;
        sequence_ = 0;
        recent_.clear();
        output.clear();
        pingEnds.clear();
    }

    void say(uint32_t at, const std::string& line) {
        size_t index = output.size();
        while (index > 0 && output[index - 1].at > at) --index;
        output.insert(output.begin() + static_cast<long long>(index),
                      Output{at, line});
    }

    void receive(const std::string& line, uint32_t now) {
        received.push_back(line);
        const std::vector<std::string> words = simSplit(line);
        if (words.empty() || words[0].rfind("zwb_", 0) != 0) return;
        const uint32_t at = now + 20;
        if (stock) {
            say(at, "invalid command");
            return;
        }
        if (locked) {
            say(at, words[0] + " is not available when debug is locked");
            return;
        }
        if (words[0] == "zwb_hello") {
            hello(at);
        } else if (words[0] == "zwb_push") {
            push_ = words[1] == "1";
            say(at, simRecord("t=push on=" + words[1] +
                              " lq=" + std::to_string(sequence_)));
        } else if (words[0] == "zwb_list") {
            list(atoi(words[1].c_str()), at);
        } else if (words[0] == "zwb_get") {
            get(atoi(words[1].c_str()), at);
        } else if (words[0] == "zwb_poll") {
            polled.push_back(atoi(words[1].c_str()));
            answerPoll(polled.back(), now + 800);
        } else if (words[0] == "zwb_set") {
            set(line, words, now);
        }
    }

    void hello(uint32_t at) {
        say(at, simRecord("t=hello v=1 build=" +
                          std::to_string(build) + " boot=" +
                          std::to_string(boot) + " up=" +
                          std::to_string(uptime(at) - lateMs / 1000) +
                          " set=" + (control ? "1" : "0") +
                          (ping ? " ping=1" : "") +
                          " dev=" + std::to_string(devices.size())));
    }

    void change(int node, int channel, const std::string& property,
                const std::string& value, uint32_t at) {
        for (SimValue& entry : devices[node].values) {
            if (entry.channel != channel || entry.property != property) {
                continue;
            }
            entry.value = value;
            entry.source = "rep";
            if (push_) say(at, simRecord(state(node, entry) + next()));
        }
    }
    void announce(int node, uint32_t at) {
        if (push_) say(at, simRecord(describe(node) + next()));
    }
    void remove(int node, uint32_t at) {
        devices.erase(node);
        if (push_) {
            say(at, simRecord("t=del n=" + std::to_string(node) + next()));
        }
    }

    void answerPoll(int node, uint32_t at) {
        if (devices.count(node) == 0 || !devices[node].present) return;
        if (build >= 20011 && devices[node].ok == 0) {
            devices[node].ok = 1;
            announce(node, at);
        }
        const SimValue first = devices[node].values[0];
        change(node, first.channel, first.property, first.value, at);
    }

  private:
    bool push_ = false;
    unsigned sequence_ = 0;
    struct Recent {
        std::string line;
        std::vector<std::string> answers;
    };
    std::deque<Recent> recent_;

    std::string next() {
        sequence_ = sequence_ >= 65535 ? 1 : sequence_ + 1;
        return " q=" + std::to_string(sequence_);
    }
    std::string describe(int node) {
        const SimDevice& device = devices[node];
        return "t=dev n=" + std::to_string(node) + " k=" + device.kind +
               " ch=" + std::to_string(device.channels) +
               " sec=" + device.security + " ok=" + std::to_string(device.ok) +
               " zone=" + std::to_string(device.zone) +
               (device.refusesAll
                    ? std::string()
                    : " ctl=" + std::to_string(device.controllable)) +
               " nr=" +
               std::to_string(device.values.size() +
                              device.capabilities.size()) +
               " name=" + device.name;
    }
    static std::string state(int node, const SimValue& value) {
        return "t=st n=" + std::to_string(node) +
               " c=" + std::to_string(value.channel) + " p=" + value.property +
               " val=" + value.value + " src=" + value.source;
    }
    std::vector<std::string> records(int node) {
        std::vector<std::string> found{describe(node)};
        for (const std::string& text : devices[node].capabilities) {
            found.push_back("t=cap n=" + std::to_string(node) + " c=0 " + text);
        }
        for (const SimValue& value : devices[node].values) {
            found.push_back(state(node, value));
        }
        return found;
    }
    uint32_t sayAll(const std::vector<std::string>& bodies, uint32_t at) {
        for (const std::string& body : bodies) {
            at += 20;
            if (loseRecords > 0) {
                --loseRecords;
                continue;
            }
            say(at, simRecord(body));
        }
        return at;
    }
    void end(const std::string& of, size_t count, int nextNode, uint32_t at) {
        say(at + 20,
            simRecord("t=end of=" + of + " cnt=" + std::to_string(count) +
                      " next=" + std::to_string(nextNode) +
                      " boot=" + std::to_string(boot) +
                      " up=" + std::to_string(uptime(at) - lateMs / 1000) +
                      " push=" + (push_ ? "1" : "0") +
                      " lq=" + std::to_string(sequence_)));
    }
    void list(int first, uint32_t at) {
        size_t count = 0;
        size_t length = 0;
        auto device = devices.lower_bound(first);
        while (device != devices.end() && length < pageLength) {
            const std::vector<std::string> bodies = records(device->first);
            at = sayAll(bodies, at);
            count += bodies.size();
            for (const std::string& body : bodies) length += body.size() + 12;
            ++device;
        }
        end("list", count, device == devices.end() ? 0 : device->first, at);
    }
    void get(int node, uint32_t at) {
        size_t count = 0;
        if (devices.count(node) != 0) {
            const std::vector<std::string> bodies = records(node);
            at = sayAll(bodies, at);
            count = bodies.size();
        }
        end(std::to_string(node), count, 0, at);
    }

    void set(const std::string& line, const std::vector<std::string>& words,
             uint32_t now) {
        const uint32_t at = now + 30;
        const size_t star = line.rfind(" *");
        char checksum[8];
        snprintf(checksum, sizeof(checksum), "%04X",
                 simCrc(line.substr(0, star)));
        if (damageCommands > 0 || words.size() != 8 ||
            line.substr(star + 2) != checksum) {
            if (damageCommands > 0) --damageCommands;
            say(at, simRecord("t=ack id=0 r=no e=crc"));
            if (answerDamageTwice) {
                say(at + 20, simRecord("t=ack id=0 r=no e=crc"));
            }
            return;
        }
        for (const Recent& recent : recent_) {
            if (recent.line != line) continue;
            for (const std::string& answer : recent.answers) {
                reply(answer, at);
            }
            return;
        }
        const std::string id = words[1];
        const std::string no = "t=ack id=" + id + " r=no e=";
        recent_.push_back(Recent{line, {}});
        if (recent_.size() > 8) recent_.pop_front();
        std::vector<std::string>& answers = recent_.back().answers;
        const uint32_t expiry =
            static_cast<uint32_t>(strtoul(words[6].c_str(), nullptr, 10));
        const int node = atoi(words[2].c_str());
        const bool isPing = ping && words[4] == "ping";
        SimDevice none;
        const bool known = devices.count(node) != 0;
        SimDevice& target = known ? devices[node] : none;
        if (refuseIds > 0) {
            --refuseIds;
            ++duplicates[id];
            answers.push_back(no + "dup");
        } else if (uptime(now) > expiry || expiry > uptime(now) + 60) {
            answers.push_back(no + "late");
        } else if (!refusal.empty()) {
            answers.push_back(no + refusal);
        } else if (!known) {
            answers.push_back(no + "node");
        } else if (isPing ? words[3] != "0" || words[5] != "1"
                          : words[4] == "ping") {
            answers.push_back(no + "value");
        } else if (isPing) {
            answers.push_back("t=ack id=" + id + " r=ok");
        } else if (target.refusesAll) {
            answers.push_back(no + "prop");
        } else if (target.ok == 0 && build < 20011) {
            answers.push_back(no + "dead");
        } else {
            answers.push_back("t=ack id=" + id + " r=ok");
        }
        reply(answers[0], at);
        if (isPing && answers[0].find("r=ok") != std::string::npos) {
            const auto last = pingEnds.find(node);
            if (last != pingEnds.end() &&
                static_cast<int32_t>(now - last->second) < 0) {
                ++overlappingPings;
            }
            pingEnds[node] = neverAct              ? now + 27000
                             : target.answersPing ? at + resultDelayMs
                                                  : at + 10000;
        }
        if (answers[0].find("r=ok") == std::string::npos || neverAct) return;
        if (isPing) pinged.push_back(node);
        if (isPing ? !target.answersPing : target.ok == 0) {
            if (isPing || !target.present) {
                answers.push_back("t=res id=" + id + " r=time");
                reply(answers[1], at + 10000);
                return;
            }
        }
        if (target.ok == 0 && resultWord == "ok") {
            target.ok = 1;
            announce(node, at + 100);
        }
        if (resultWord == "ok" && !isPing) ++ran[id];
        const std::string result = "t=res id=" + id + " r=" + resultWord;
        answers.push_back(result);
        const uint32_t done = at + resultDelayMs;
        if (resultFirst) reply(result, done);
        if (resultWord == "ok" && !isPing) {
            ++operated;
            change(atoi(words[2].c_str()), atoi(words[3].c_str()), words[4],
                   words[5], done + 5);
        }
        if (!resultFirst) reply(result, done + 10);
    }
    void reply(const std::string& body, uint32_t at) {
        int& lose = body.rfind("t=ack", 0) == 0 ? loseAcks : loseResults;
        if (lose > 0) {
            --lose;
            return;
        }
        say(at, simRecord(body));
    }
};

// One of each, and a name that needs escaping in JSON.
inline void simDevices(SimPanel& panel) {
    panel.devices[5] = {"switch", 1, "Porch%20Light", {{0, "on", "0", "rep"}}};
    panel.devices[6] = {"dimmer", 1, "Hall", {{0, "level", "45", "old"}}};
    panel.devices[9] = {"lock",
                        1,
                        "Side%20%22A%5CB%22%20Door",
                        {{0, "lock", "locked", "rep"}, {0, "bat", "80", "old"}}};
    panel.devices[14] = {"sensor", 1, "Window", {{0, "open", "-", "old"}}};
    panel.devices[14].ok = 0;
    panel.devices[14].zone = 20;
    panel.devices[20] = {
        "switch", 2, "Box", {{1, "on", "0", "old"}, {2, "on", "-", "old"}}};
    panel.devices[30] = {"thermostat",
                         1,
                         "Living",
                         {{0, "temp", "70.5", "rep"},
                          {0, "unit", "F", "rep"},
                          {0, "mode", "heat", "rep"},
                          {0, "fan", "auto", "old"},
                          {0, "heat", "68.0", "rep"},
                          {0, "cool", "76.0", "old"}},
                         {"p=mode vals=off,heat,cool", "p=fan vals=auto,on",
                          "p=heat min=45.0 max=85.0 step=1.0",
                          "p=cool min=60.0 max=- step=1.0"}};
}
