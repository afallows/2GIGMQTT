#pragma once

// Just enough of Arduino-ESP32 to run PanelBridge and MqttService on a PC.
// Time only moves when the test moves it.

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <deque>
#include <functional>
#include <string>

extern uint32_t hostMillis;
inline uint32_t millis() { return hostMillis; }
inline void delay(uint32_t ms) { hostMillis += ms; }
inline uint32_t esp_random() { return 4999; }

#define F(text) (text)
using std::max;
using std::min;
inline bool isDigit(int value) { return value >= '0' && value <= '9'; }
inline bool isAlpha(int value) { return isalpha(value) != 0; }

constexpr int INPUT = 0;
inline void pinMode(int, int) {}

class String {
  public:
    String(const char* text = "") : text_(text) {}
    String(const std::string& text) : text_(text) {}
    explicit String(char value) : text_(1, value) {}
    explicit String(int value) : text_(std::to_string(value)) {}
    explicit String(unsigned value) : text_(std::to_string(value)) {}
    explicit String(long value) : text_(std::to_string(value)) {}
    explicit String(unsigned long value) : text_(std::to_string(value)) {}
    explicit String(unsigned long long v) : text_(std::to_string(v)) {}

    const char* c_str() const { return text_.c_str(); }
    unsigned length() const { return static_cast<unsigned>(text_.size()); }
    bool isEmpty() const { return text_.empty(); }
    void reserve(size_t size) { text_.reserve(size); }
    char operator[](size_t index) const {
        return index < text_.size() ? text_[index] : '\0';
    }
    const char* begin() const { return text_.data(); }
    const char* end() const { return text_.data() + text_.size(); }
    bool operator==(const String& other) const { return text_ == other.text_; }
    bool operator==(const char* other) const { return text_ == other; }
    bool operator!=(const String& other) const { return text_ != other.text_; }
    bool operator!=(const char* other) const { return text_ != other; }
    template <typename T>
    String& operator+=(const T& value) {
        text_ += String(value).text_;
        return *this;
    }
    String& operator+=(uint8_t value) { return *this += unsigned(value); }
    String& operator+=(int8_t value) { return *this += int(value); }
    String& operator+=(uint16_t value) { return *this += unsigned(value); }
    template <typename T>
    friend String operator+(String left, const T& right) {
        left += right;
        return left;
    }
    int indexOf(const char* text, int from = 0) const {
        return position(text_.find(text, static_cast<size_t>(from)));
    }
    int indexOf(const String& text, int from = 0) const {
        return indexOf(text.c_str(), from);
    }
    int indexOf(char value, int from = 0) const {
        return position(text_.find(value, static_cast<size_t>(from)));
    }
    int lastIndexOf(char value) const { return position(text_.rfind(value)); }
    int lastIndexOf(const char* text) const {
        return position(text_.rfind(text));
    }
    String substring(int from) const { return substring(from, length()); }
    String substring(int from, int to) const {
        const int size = static_cast<int>(text_.size());
        if (from > to) std::swap(from, to);
        if (from >= size) return String();
        if (to > size) to = size;
        return String(text_.substr(static_cast<size_t>(from),
                                   static_cast<size_t>(to - from)));
    }
    bool startsWith(const String& other) const {
        return text_.compare(0, other.text_.size(), other.text_) == 0;
    }
    bool endsWith(const String& other) const {
        return text_.size() >= other.text_.size() &&
               text_.compare(text_.size() - other.text_.size(),
                             std::string::npos, other.text_) == 0;
    }
    void trim() {
        size_t start = 0;
        size_t stop = text_.size();
        while (start < stop && space(text_[start])) ++start;
        while (stop > start && space(text_[stop - 1])) --stop;
        text_ = text_.substr(start, stop - start);
    }
    void toLowerCase() {
        for (char& value : text_) value = static_cast<char>(tolower(value));
    }
    void remove(size_t index) { text_.erase(index); }
    void remove(size_t index, size_t count) { text_.erase(index, count); }
    void replace(const String& from, const String& to) {
        size_t at = 0;
        while ((at = text_.find(from.text_, at)) != std::string::npos) {
            text_.replace(at, from.text_.size(), to.text_);
            at += to.text_.size();
        }
    }
    void replace(char from, char to) {
        for (char& value : text_) {
            if (value == from) value = to;
        }
    }
    long toInt() const { return atol(text_.c_str()); }
    float toFloat() const { return static_cast<float>(atof(text_.c_str())); }
    bool equalsIgnoreCase(String other) const {
        String self = *this;
        self.toLowerCase();
        other.toLowerCase();
        return self == other;
    }

  private:
    std::string text_;
    static bool space(char value) {
        return isspace(static_cast<unsigned char>(value)) != 0;
    }
    static int position(size_t found) {
        return found == std::string::npos ? -1 : static_cast<int>(found);
    }
};

enum hardwareSerial_error_t {
    UART_BREAK_ERROR, UART_BUFFER_FULL_ERROR, UART_FIFO_OVF_ERROR,
    UART_FRAME_ERROR, UART_PARITY_ERROR
};
constexpr uint32_t SERIAL_8N1 = 0;

class HardwareSerial {
  public:
    std::deque<uint8_t> input;
    std::string output;

    void begin(uint32_t, uint32_t, int, int) {}
    void end() {}
    void setRxBufferSize(size_t) {}
    void setTxBufferSize(size_t) {}
    bool setPins(int, int) { return true; }
    void flush(bool) {}
    void onReceiveError(std::function<void(hardwareSerial_error_t)>) {}
    int available() const { return static_cast<int>(input.size()); }
    int read() {
        if (input.empty()) return -1;
        const uint8_t value = input.front();
        input.pop_front();
        return value;
    }
    int read(uint8_t* data, size_t size) {
        size_t count = 0;
        for (; count < size && !input.empty(); ++count) {
            data[count] = static_cast<uint8_t>(read());
        }
        return static_cast<int>(count);
    }
    size_t write(char value) {
        output += value;
        return 1;
    }
    size_t write(const uint8_t* data, size_t size) {
        output.append(reinterpret_cast<const char*>(data), size);
        return size;
    }
    template <typename T>
    void print(const T&) {}
    template <typename T>
    void println(const T&) {}
};
extern HardwareSerial Serial;
extern HardwareSerial Serial1;
