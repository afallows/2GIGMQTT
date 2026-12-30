#pragma once

#include <Arduino.h>

#include "Gc2State.h"

// Keeps zone names and types across restarts, so a listen-only bridge does not
// have to hear every door again. Values come from the panel's zone table when
// the bridge may read it, or are learned from what the panel prints anyway.
class ZoneMemory {
  public:
    explicit ZoneMemory(Gc2State& state) : state_(state) {}

    // Restores saved zones. With showUnheard, restored zones are published
    // before they first report; otherwise they appear once heard or polled.
    void begin(bool showUnheard);
    void loop();
    void forget();
    static void erase();

  private:
    Gc2State& state_;
    uint8_t nextZone_ = 1;
    uint32_t nextCheckAt_ = 0;

    void save(uint8_t zone);
};
