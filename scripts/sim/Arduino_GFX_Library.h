// Host shim for Arduino_GFX_Library.h so src/board_display.h compiles natively.
#pragma once

#include <stdint.h>

#define GFX_NOT_DEFINED -1

class Arduino_G {};

class Arduino_Canvas {
protected:
  uint16_t *_framebuffer = nullptr;

public:
  virtual ~Arduino_Canvas() = default;
  virtual bool begin(int32_t speed = GFX_NOT_DEFINED) { (void)speed; return true; }
  virtual void flush(bool force_flush = false) { (void)force_flush; }
};
