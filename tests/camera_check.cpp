#include "camera.h"
#include <iostream>
using namespace youcam;
// Opt-in hardware check. Never opened by ctest; no images or audio are saved.
int wmain(int argc, wchar_t **argv) {
    try {
        Apartment apartment;
        check(MFStartup(MF_VERSION), "Initialize multimedia");
        auto devices = Camera::devices();
        for (const auto &device : devices)
            std::cout << "Camera: " << narrow(device.name) << std::endl;
        if (argc < 2)
            return 0;
        if (std::wstring(argv[1]) == L"--switch") {
            Camera camera;
            for (int round = 0; round < 2; ++round) {
                for (const auto &device : devices) {
                    std::cout << "Opening: " << narrow(device.name) << std::endl;
                    camera.start(device.id);
                    int count = 0;
                    std::shared_ptr<const Frame> previous;
                    for (int i = 0; i < 500 && count < 15; ++i) {
                        auto frame = camera.frames.get(true);
                        if (frame && frame != previous) { ++count; previous = frame; }
                        Sleep(20);
                    }
                    if (count < 15) throw std::runtime_error("Switch did not produce live frames.");
                    std::cout << "Received frames; switching away from " << narrow(camera.name) << std::endl;
                }
            }
            std::cout << "Closing last camera" << std::endl;
            camera.shutdown();
            MFShutdown();
            std::cout << "PASS: repeated device switching and shutdown." << std::endl;
            return 0;
        }
        for (const auto &device : devices) {
            if (device.name.find(argv[1]) == std::wstring::npos)
                continue;
            std::mutex mutex;
            std::condition_variable ready;
            int received = 0;
            int64_t totalAge = 0, maxAge = 0, firstTime = 0, lastTime = 0;
            Camera camera;
            camera.onFrame = [&] {
                const auto now = clock100ns();
                const auto age = now - camera.frames.get()->capturedAt;
                std::lock_guard lock(mutex);
                if (received >= 120) return;
                if (!received) firstTime = now;
                lastTime = now;
                totalAge += age;
                maxAge = std::max(maxAge, age);
                if (++received == 120) ready.notify_one();
            };
            camera.start(device.id);
            std::unique_lock lock(mutex);
            const bool complete = ready.wait_for(lock, std::chrono::seconds(30), [&] { return received == 120; });
            lock.unlock();
            // Join the callback before its local state goes out of scope.
            auto mode = camera.mode;
            const bool deviceTime = camera.deviceTimestamps;
            camera.shutdown();
            if (!complete) throw std::runtime_error("Camera did not supply 120 live frames within thirty seconds.");
            std::cout << "PASS: " << narrow(camera.name) << " " << mode.width << 'x'
                      << mode.height << " @ " << mode.rateNumerator << '/'
                      << mode.rateDenominator << " fps; " << received << " live frames.\n";
            std::cout << "DeviceId: " << narrow(device.id) << '\n';
            std::cout << "Timestamp: " << (deviceTime ? "driver QPC" : "delivery fallback")
                      << "; mean/max frame age: " << totalAge / received / 10000.0 << "/"
                      << maxAge / 10000.0 << " ms; observed fps: "
                      << (received - 1) * 10000000.0 / (lastTime - firstTime) << '\n';
            MFShutdown();
            return 0;
        }
        throw std::runtime_error("Requested camera is not connected.");
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
