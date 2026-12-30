// The viewer's choices for the open-ms2130 FRC buffer mode (tear-free / low latency / extreme), without a stick.
#define LLMON_NO_LIBUSB
#include "../src/platform.hpp"
#include "../src/ms2130.hpp"
#include <cstdlib>

static void expect(bool ok, const char *what) {
    if (!ok) { std::cerr << "FRC mode: " << what << '\n'; std::exit(1); }
}

int main() {
    using namespace ms2130;
    expect(frc_on_start(0) == 1, "tear-free becomes low latency while the viewer runs");
    expect(frc_on_start(1) == -1, "low latency is left alone");
    expect(frc_on_start(2) == -1, "extreme is never replaced by low latency");
    expect(frc_on_start(-1) == -1, "nothing is set on firmware without the setting");
    expect(frc_toggle(1, 1) == 0 && frc_toggle(2, 2) == 0, "L switches a fast mode to tear-free");
    expect(frc_toggle(0, 1) == 1, "L switches tear-free to low latency");
    expect(frc_toggle(0, 2) == 2, "L goes back to extreme on a stick that was in it");
    expect(frc_toggle(0, 0) == 1 && frc_toggle(0, -1) == 1, "L never sends a mode the stick didn't report");
    expect(std::string(frc_name(0)) == "tear-free" && std::string(frc_name(1)) == "low-latency"
           && std::string(frc_name(2)) == "extreme", "mode names");
    expect(aspect_next(1, 2) == 2 && aspect_next(2, 2) == 0 && aspect_next(0, 2) == 1, "P goes through all three layouts");
    expect(aspect_next(1, 1) == 0 && aspect_next(0, 1) == 1, "P never sets native on a card without it");
    expect(aspect_next(2, 1) == 0, "P leaves an unknown layout for stretch");
    return 0;
}
