#pragma once

#include "Arduino.h"

enum wifi_power_t { WIFI_POWER_11dBm };

// The Telnet client; one connection, whose text the test can set and read.
struct HostSocket {
    bool open = false;
    std::deque<uint8_t> input;
    std::string output;
};
extern HostSocket hostSocket;

class WiFiClient {
  public:
    explicit operator bool() const { return attached_ && hostSocket.open; }
    bool connected() const { return attached_ && hostSocket.open; }
    void attach() { attached_ = true; }
    void stop() {
        if (attached_) hostSocket.open = false;
        attached_ = false;
    }
    int fd() const { return 1; }
    int available() const {
        return attached_ ? static_cast<int>(hostSocket.input.size()) : 0;
    }
    int read() {
        if (hostSocket.input.empty()) return -1;
        const uint8_t value = hostSocket.input.front();
        hostSocket.input.pop_front();
        return value;
    }
    void setNoDelay(bool) {}
    void setSocketOption(int, int, const void*, size_t) {}
    void print(const String&) {}

  private:
    bool attached_ = false;
};

class WiFiServer {
  public:
    explicit WiFiServer(uint16_t) {}
    void begin() {}
    void end() {}
    void setNoDelay(bool) {}
    bool hasClient() const { return hostSocket.open && !taken_; }
    WiFiClient accept() {
        WiFiClient client;
        client.attach();
        taken_ = true;
        return client;
    }

  private:
    bool taken_ = false;
};
