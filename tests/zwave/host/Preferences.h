#pragma once

#include <map>

#include "Arduino.h"

extern std::map<std::string, std::string> hostFlash;
extern int hostFlashWrites;

class Preferences {
  public:
    bool begin(const char* name, bool) {
        prefix_ = std::string(name) + "/";
        return true;
    }
    void end() {}
    void clear() { hostFlash.clear(); }
    bool isKey(const char* key) const {
        return hostFlash.count(prefix_ + key) != 0;
    }
    void remove(const char* key) {
        ++hostFlashWrites;
        hostFlash.erase(prefix_ + key);
    }
    String getString(const char* key, const char* fallback) const {
        return isKey(key) ? String(hostFlash[prefix_ + key]) : String(fallback);
    }
    size_t putString(const char* key, const String& value) {
        return putBytes(key, value.c_str(), value.length());
    }
    size_t getBytesLength(const char* key) const {
        return isKey(key) ? hostFlash[prefix_ + key].size() : 0;
    }
    size_t getBytes(const char* key, void* data, size_t size) const {
        const size_t length = getBytesLength(key);
        if (length == 0 || length > size) return 0;
        memcpy(data, hostFlash[prefix_ + key].data(), length);
        return length;
    }
    size_t putBytes(const char* key, const void* data, size_t size) {
        ++hostFlashWrites;
        hostFlash[prefix_ + key] =
            std::string(static_cast<const char*>(data), size);
        return size;
    }

  private:
    std::string prefix_;
};
