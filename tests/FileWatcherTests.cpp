#include "../src/FileWatcher.hpp"
#include "../src/DirectoryWatcher.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using atr::FileWatcher;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        root_ = fs::temp_directory_path() /
                ("atr-file-watcher-tests-" + std::to_string(stamp));
        std::error_code error;
        fs::create_directories(root_, error);
        if (error) {
            throw std::runtime_error("could not create temporary directory: " +
                                     error.message());
        }
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        fs::remove_all(root_, ignored);
    }

    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

    [[nodiscard]] const fs::path& path() const { return root_; }

private:
    fs::path root_;
};

void writeFile(const fs::path& file, const std::string& contents) {
    std::ofstream output(file, std::ios::binary | std::ios::trunc);
    if (!output) {
        throw std::runtime_error("could not open temporary file for writing");
    }
    output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    output.close();
    if (!output) {
        throw std::runtime_error("could not write temporary file");
    }
}

bool containsPath(const std::vector<fs::path>& paths, const fs::path& expected) {
    const auto normalized = fs::absolute(expected).lexically_normal();
    for (const auto& path : paths) {
        if (path == normalized) {
            return true;
        }
    }
    return false;
}

void settleWithoutChanges(FileWatcher& watcher, std::chrono::milliseconds duration) {
    const auto deadline = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < deadline) {
        require(watcher.takeChanged().empty(),
                "watcher reported a change while establishing a baseline");
        std::this_thread::sleep_for(2ms);
    }
    require(watcher.takeChanged().empty(), "watcher retained an unexpected baseline event");
}

void waitForPath(FileWatcher& watcher,
                 const fs::path& expected,
                 std::chrono::milliseconds timeout,
                 const std::string& context) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto changed = watcher.takeChanged();
        if (containsPath(changed, expected)) {
            return;
        }
        std::this_thread::sleep_for(2ms);
    }
    throw std::runtime_error("timed out waiting for " + context);
}

void testInitialObservationAndWrite() {
    TemporaryDirectory temporary;
    const auto file = temporary.path() / "texture.png";
    writeFile(file, "before");

    FileWatcher watcher(5ms, 25ms, 3);
    watcher.setPaths({file});
    settleWithoutChanges(watcher, 100ms);

    writeFile(file, "after");
    waitForPath(watcher, file, 500ms, "a changed texture");
}

void testRapidWritesAreDebouncedAndCoalesced() {
    TemporaryDirectory temporary;
    const auto file = temporary.path() / "rapid.png";
    writeFile(file, "0000");

    FileWatcher watcher(5ms, 35ms, 3);
    watcher.setPaths({file});
    settleWithoutChanges(watcher, 100ms);

    writeFile(file, "1111");
    std::this_thread::sleep_for(6ms);
    writeFile(file, "2222");
    std::this_thread::sleep_for(6ms);
    writeFile(file, "3333");

    waitForPath(watcher, file, 500ms, "a debounced rapid write");
    std::this_thread::sleep_for(100ms);
    require(watcher.takeChanged().empty(),
            "rapid writes produced more than one coalesced notification");
}

void testDeleteAndRecreate() {
    TemporaryDirectory temporary;
    const auto file = temporary.path() / "delete-recreate.png";
    writeFile(file, "original");

    FileWatcher watcher(5ms, 25ms, 3);
    watcher.setPaths({file});
    settleWithoutChanges(watcher, 100ms);

    fs::remove(file);
    waitForPath(watcher, file, 500ms, "deletion");

    writeFile(file, "recreated");
    waitForPath(watcher, file, 500ms, "recreation");
}

void testRetryIsDelayedBoundedAndResetByNewEdit() {
    TemporaryDirectory temporary;
    const auto file = temporary.path() / "retry.png";
    writeFile(file, "original");

    FileWatcher watcher(5ms, 35ms, 3);
    watcher.setPaths({file});
    settleWithoutChanges(watcher, 100ms);

    writeFile(file, "broken");
    waitForPath(watcher, file, 500ms, "the initial failed decode");

    const auto retryStarted = std::chrono::steady_clock::now();
    require(watcher.retry(file), "first retry was rejected unexpectedly");
    std::this_thread::sleep_for(10ms);
    require(watcher.takeChanged().empty(), "retry was delivered before its delay elapsed");
    waitForPath(watcher, file, 500ms, "the delayed retry");
    require(std::chrono::steady_clock::now() - retryStarted >= 35ms,
            "retry was delivered before the debounce interval");

    for (int attempt = 0; attempt < 2; ++attempt) {
        require(watcher.retry(file), "retry budget ended too early");
        waitForPath(watcher, file, 500ms, "a bounded retry");
    }
    require(!watcher.retry(file), "retry budget was not bounded");

    // A new stable edit starts a fresh retry budget.
    writeFile(file, "newer-broken-edit");
    waitForPath(watcher, file, 500ms, "a newer edit");
    require(watcher.retry(file), "newer edit did not reset retry budget");
    waitForPath(watcher, file, 500ms, "retry after newer edit");
}

void testSetPathsPreservesExistingStateAndStopsRemovedPaths() {
    TemporaryDirectory temporary;
    const auto file = temporary.path() / "paths.png";
    writeFile(file, "original");

    FileWatcher watcher(5ms, 25ms, 3);
    watcher.setPaths({file});
    settleWithoutChanges(watcher, 100ms);

    watcher.setPaths({file, file});
    settleWithoutChanges(watcher, 80ms);

    writeFile(file, "first-edit");
    waitForPath(watcher, file, 500ms, "an edit after repeated setPaths");

    watcher.setPaths({});
    writeFile(file, "ignored-edit");
    std::this_thread::sleep_for(100ms);
    require(watcher.takeChanged().empty(), "removed path continued producing events");

    watcher.setPaths({file});
    settleWithoutChanges(watcher, 100ms);
    writeFile(file, "edit-after-readd");
    waitForPath(watcher, file, 500ms, "an edit after re-adding a path");
}

void testShutdownStopsPromptly() {
    TemporaryDirectory temporary;
    const auto file = temporary.path() / "shutdown.png";
    writeFile(file, "content");

    const auto started = std::chrono::steady_clock::now();
    {
        FileWatcher watcher(5000ms, 400ms, 3);
        watcher.setPaths({file});
    }
    require(std::chrono::steady_clock::now() - started < 500ms,
            "watcher destructor waited for the full polling interval");
}

#ifdef _WIN32
void testDirectoryNotificationsDiscoverNewResources() {
    TemporaryDirectory temporary;
    atr::DirectoryWatcher watcher(temporary.path());
    std::this_thread::sleep_for(150ms);
    writeFile(temporary.path() / "ignored.txt", "not a resource");
    std::this_thread::sleep_for(550ms);
    require(watcher.takeChanged().empty(), "directory watcher reported unrelated file");
    auto file = temporary.path() / "new.png";
    writeFile(file, "part-one");
    std::this_thread::sleep_for(100ms);
    writeFile(file, "complete");
    require(watcher.takeChanged().empty(), "directory watcher did not debounce saves");
    auto deadline = std::chrono::steady_clock::now() + 2s;
    bool found = false;
    while (!found && std::chrono::steady_clock::now() < deadline) {
        for (auto const& path : watcher.takeChanged()) found |= path.filename() == "new.png";
        std::this_thread::sleep_for(10ms);
    }
    require(found, "directory watcher missed a newly created PNG");
    fs::create_directories(temporary.path() / "nested");
    writeFile(temporary.path() / "nested" / "atlas.plist", "new atlas");
    deadline = std::chrono::steady_clock::now() + 2s;
    found = false;
    while (!found && std::chrono::steady_clock::now() < deadline) {
        for (auto const& path : watcher.takeChanged()) found |= path.filename() == "atlas.plist";
        std::this_thread::sleep_for(10ms);
    }
    require(found, "directory watcher missed a plist in a new subfolder");
}

void testWindowsDetectsSameSizeReplacementWithRestoredWriteTime() {
    TemporaryDirectory temporary;
    const auto file = temporary.path() / "same-size.png";
    writeFile(file, "AAAA");
    const auto originalWriteTime = fs::last_write_time(file);

    FileWatcher watcher(5ms, 25ms, 3);
    watcher.setPaths({file});
    settleWithoutChanges(watcher, 100ms);

    writeFile(file, "BBBB");
    std::error_code error;
    fs::last_write_time(file, originalWriteTime, error);
    require(!error, "could not restore timestamp for Windows identity test");
    waitForPath(watcher, file, 500ms,
                "a same-size replacement with a preserved write time");
}
#endif

} // namespace

int main() {
    const std::vector<std::pair<const char*, std::function<void()>>> tests = {
        {"initial observation and write", testInitialObservationAndWrite},
        {"rapid writes", testRapidWritesAreDebouncedAndCoalesced},
        {"delete and recreate", testDeleteAndRecreate},
        {"retry", testRetryIsDelayedBoundedAndResetByNewEdit},
        {"setPaths", testSetPathsPreservesExistingStateAndStopsRemovedPaths},
        {"shutdown", testShutdownStopsPromptly},
#ifdef _WIN32
        {"Windows same-size replacement", testWindowsDetectsSameSizeReplacementWithRestoredWriteTime},
        {"recursive directory notifications", testDirectoryNotificationsDiscoverNewResources},
#endif
    };

    try {
        for (const auto& [name, test] : tests) {
            test();
            std::cout << "PASS: " << name << '\n';
        }
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
