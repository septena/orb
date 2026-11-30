// Minimal host shim for compiling src/face.cpp and src/text.cpp natively.
#pragma once

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct SimSerial {
  void println(const char *) {}
  void printf(const char *, ...) {}
};
static SimSerial Serial;
