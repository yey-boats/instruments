#include "epaper_status.h"

namespace epaper_status {

int battery_percent(int mv) {
    if (mv <= 0) return 0;
    // ZECTRIX vendor firmware's single-cell Li-ion curve (mV -> %).
    long p = (-1L * mv * mv + 9016L * mv - 19189000L) / 10000L;
    if (p > 100) p = 100;
    if (p < 0) p = 0;
    return (int)((p + 2) / 5 * 5);
}

}  // namespace epaper_status
