#include "core/boot.h"

#include "core/log.h"
#include "core/platform.h"

namespace fx::boot {

double msSinceProcessStart() { return platform::msSinceProcessStart(); }

static double g_start = 0.0;

void mark(const char* label)
{
    FX_INFO("[boot] %-28s %8.2f ms", label, msSinceProcessStart() - g_start);
}

void restart() { g_start = msSinceProcessStart(); }

}  // namespace fx::boot
