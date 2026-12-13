// Godot invokes the blocking API. Keep its behavior identical on single-threaded targets.
#define ENABLE_VHACD_IMPLEMENTATION 1
#define VHACD_DISABLE_THREADING 1
#include "VHACD.h"
