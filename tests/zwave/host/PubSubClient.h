#pragma once

#include <map>
#include <set>
#include <vector>

#include "WiFi.h"

// The broker, as far as this bridge can see it.
struct HostBroker {
    struct Message {
        std::string topic;
        std::string payload;
        bool retained;
    };
    bool up = true;
    bool connected = false;
    std::map<std::string, std::string> retained;
    std::vector<Message> log;
    std::set<std::string> subscriptions;
    std::deque<Message> toBridge;
};
extern HostBroker hostBroker;

class PubSubClient {
  public:
    using Callback = std::function<void(char*, uint8_t*, unsigned int)>;

    explicit PubSubClient(WiFiClient&) {}
    void setBufferSize(uint16_t size) { size_ = size; }
    void setSocketTimeout(uint16_t) {}
    void setKeepAlive(uint16_t) {}
    void setCallback(Callback callback) { callback_ = callback; }
    void setServer(const char*, uint16_t) {}
    int state() const { return 0; }
    bool connected() const { return hostBroker.connected; }
    void disconnect() { hostBroker.connected = false; }
    bool connect(const char*, const char*, int, bool, const char*) {
        hostBroker.subscriptions.clear();
        hostBroker.toBridge.clear();
        return hostBroker.connected = hostBroker.up;
    }
    bool connect(const char* id, const char*, const char*, const char* topic,
                 int qos, bool retain, const char* payload) {
        return connect(id, topic, qos, retain, payload);
    }
    bool subscribe(const char* topic) {
        hostBroker.subscriptions.insert(topic);
        const auto kept = hostBroker.retained.find(topic);
        if (kept != hostBroker.retained.end()) {
            hostBroker.toBridge.push_back({topic, kept->second, true});
        }
        return true;
    }
    bool publish(const char* topic, const char* payload, bool retained) {
        if (!hostBroker.connected ||
            strlen(topic) + strlen(payload) + 7 > size_) {
            return false;
        }
        hostBroker.log.push_back({topic, payload, retained});
        if (retained && payload[0] == '\0') {
            hostBroker.retained.erase(topic);
        } else if (retained) {
            hostBroker.retained[topic] = payload;
        }
        return true;
    }
    bool loop() {
        if (hostBroker.toBridge.empty()) return true;
        HostBroker::Message message = hostBroker.toBridge.front();
        hostBroker.toBridge.pop_front();
        // As in the real one, the payload has no terminator.
        std::vector<uint8_t> payload(message.payload.begin(),
                                     message.payload.end());
        message.topic.push_back('\0');
        callback_(&message.topic[0], payload.data(),
                  static_cast<unsigned int>(payload.size()));
        return true;
    }

  private:
    size_t size_ = 256;
    Callback callback_;
};
