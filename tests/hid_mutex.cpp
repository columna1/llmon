// Build with MinGW: g++ -std=c++17 -static tests/hid_mutex.cpp -o build/hid_mutex.exe
#include "../src/platform.hpp"
#include "../src/ms2130.hpp"
#include <cassert>
#include <thread>

int main() {
    using namespace ms2130::winusb;
    // Reference name from the open-ms2130-ctl algorithm for this synthetic HID path.
    Handle owner(CreateMutexA(nullptr, TRUE, "Local\\open-ms2130-hid-63ee51227923a659"));
    assert(owner.ok() && GetLastError() != ERROR_ALREADY_EXISTS);
    Handle same(open_hid_mutex(LR"(\\?\HID#VID_345F&PID_2131&MI_04#Test)"));
    Handle other(open_hid_mutex(LR"(\\?\HID#VID_345F&PID_2131&MI_04#Other)"));
    assert(same.ok() && other.ok());
    std::thread contender([&] {
        assert(WaitForSingleObject(same.h, 0) == WAIT_TIMEOUT);
        assert(WaitForSingleObject(other.h, 0) == WAIT_OBJECT_0);
        assert(ReleaseMutex(other.h));
    });
    contender.join();
    assert(ReleaseMutex(owner.h));
    std::thread interrupted([&] {
        assert(WaitForSingleObject(same.h, 0) == WAIT_OBJECT_0);
        // Simulate a client exiting without releasing its mutex.
    });
    interrupted.join();
    assert(WaitForSingleObject(owner.h, 0) == WAIT_ABANDONED);
    assert(ReleaseMutex(owner.h));
}
