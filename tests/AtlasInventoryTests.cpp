#include "../src/AtlasInventory.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

using namespace std::chrono_literals;
namespace fs = std::filesystem;

void require(bool condition, std::string const& message) {
    if (!condition) throw std::runtime_error(message);
}

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        m_root = fs::temp_directory_path()
            / ("atr-atlas-inventory-tests-" + std::to_string(stamp));
        std::error_code error;
        fs::create_directories(m_root, error);
        if (error) throw std::runtime_error("could not create temporary directory");
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        fs::remove_all(m_root, ignored);
    }

    fs::path path() const { return m_root; }

private:
    fs::path m_root;
};

void writeFile(fs::path const& path, std::string const& text) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) throw std::runtime_error("could not open test property list");
    output.write(text.data(), static_cast<std::streamsize>(text.size()));
    output.close();
    if (!output) throw std::runtime_error("could not write test property list");
}

std::string format3Document(std::string textureName = "sheet.png") {
    return R"XML(<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>frames</key><dict>
  <key>hero.png</key><dict>
    <key>spriteSize</key><string>{32,32}</string>
    <key>spriteOffset</key><string>{0,0}</string>
    <key>spriteSourceSize</key><string>{32,32}</string>
    <key>textureRect</key><string>{{0,0},{32,32}}</string>
    <key>textureRotated</key><false/>
    <key>aliases</key><array><string>hero-alias.png</string></array>
  </dict>
  <key>enemy.png</key><dict>
    <key>spriteSize</key><string>{16,16}</string>
    <key>spriteOffset</key><string>{0,0}</string>
    <key>spriteSourceSize</key><string>{16,16}</string>
    <key>textureRect</key><string>{{32,0},{16,16}}</string>
  </dict>
</dict>
<key>metadata</key><dict>
  <key>format</key><integer>3</integer>
  <key>textureFileName</key><string>)XML" + textureName + R"XML(</string>
</dict>
</dict></plist>)XML";
}

std::string legacyDocument(int format) {
    std::string frame;
    if (format == 0) {
        frame =
            "<key>x</key><integer>0</integer>"
            "<key>y</key><integer>0</integer>"
            "<key>width</key><integer>8</integer>"
            "<key>height</key><integer>8</integer>"
            "<key>offsetX</key><integer>0</integer>"
            "<key>offsetY</key><integer>0</integer>";
    } else {
        frame =
            "<key>frame</key><string>{{0,0},{8,8}}</string>"
            "<key>offset</key><string>{0,0}</string>"
            "<key>sourceSize</key><string>{8,8}</string>";
        if (format == 2) frame += "<key>rotated</key><true/>";
    }
    return "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>"
        "<key>frames</key><dict><key>legacy.png</key><dict>"
        + frame + "</dict></dict>"
        "<key>metadata</key><dict><key>format</key><integer>"
        + std::to_string(format) + "</integer></dict>"
        "</dict></plist>";
}

void testFormat3FramesAndAliases() {
    TemporaryDirectory temporary;
    auto path = temporary.path() / "sheet.plist";
    writeFile(path, format3Document());

    auto document = atr::readAtlasInventory(path);
    require(document.status == atr::InventoryStatus::Ready,
        "format 3 plist was not accepted");
    require(document.version.exists, "ready document has no file version");
    require(document.format == 3, "format 3 was not retained");
    require(document.textureFileName == "sheet.png", "texture filename was not read");
    require(document.frames.size() == 2 && document.frames[0] == "hero.png"
        && document.frames[1] == "enemy.png", "frame names were not retained");
    require(document.aliases.size() == 1
        && document.aliases[0] == std::pair<std::string, std::string>{
            "hero-alias.png", "hero.png"}, "format 3 alias was not retained");
}

void testMetadataFallbacks() {
    TemporaryDirectory temporary;
    auto fallbackPath = temporary.path() / "fallback.plist";
    auto fallback = format3Document("");
    auto marker = std::string("<key>textureFileName</key><string></string>");
    auto replacement = std::string(
        "<key>textureFileName</key><string></string>\n"
        "  <key>realTextureFileName</key><string>sheet-hd.png</string>");
    auto position = fallback.find(marker);
    require(position != std::string::npos, "could not create fallback fixture");
    fallback.replace(position, marker.size(), replacement);
    writeFile(fallbackPath, fallback);
    auto real = atr::readAtlasInventory(fallbackPath);
    require(real.status == atr::InventoryStatus::Ready
        && real.textureFileName == "sheet-hd.png", "realTextureFileName fallback failed");

    auto implicitPath = temporary.path() / "implicit.plist";
    auto implicitFixture = format3Document();
    auto textureKey = implicitFixture.find("<key>textureFileName</key>");
    require(textureKey != std::string::npos, "could not locate texture metadata fixture");
    auto textureEnd = implicitFixture.find("</string>", textureKey);
    require(textureEnd != std::string::npos, "could not locate texture metadata end fixture");
    implicitFixture.erase(textureKey, textureEnd + std::string("</string>").size() - textureKey);
    writeFile(implicitPath, implicitFixture);
    auto implicit = atr::readAtlasInventory(implicitPath);
    require(implicit.status == atr::InventoryStatus::Ready
        && implicit.textureFileName == "implicit.png",
        "implicit PNG fallback failed");
}

void testLegacyFormats() {
    TemporaryDirectory temporary;
    for (int format = 0; format <= 2; ++format) {
        auto path = temporary.path() / ("format-" + std::to_string(format) + ".plist");
        writeFile(path, legacyDocument(format));
        auto document = atr::readAtlasInventory(path);
        require(document.status == atr::InventoryStatus::Ready
            && document.format == format && document.frames.size() == 1,
            "legacy atlas format was not accepted: " + std::to_string(format));
    }
}

void testNotAtlasAndMalformed() {
    TemporaryDirectory temporary;
    auto notAtlasPath = temporary.path() / "particle.plist";
    writeFile(notAtlasPath,
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>"
        "<key>metadata</key><dict><key>format</key><integer>1</integer></dict>"
        "</dict></plist>");
    auto notAtlas = atr::readAtlasInventory(notAtlasPath);
    require(notAtlas.status == atr::InventoryStatus::NotAtlas,
        "plist without frames was not classified as NotAtlas");

    auto malformedPath = temporary.path() / "broken.plist";
    writeFile(malformedPath,
        "<?xml version=\"1.0\"?><plist><dict><key>frames</key><dict>");
    auto malformed = atr::readAtlasInventory(malformedPath);
    require(malformed.status == atr::InventoryStatus::Retry,
        "truncated XML was not retryable");

    auto missing = atr::readAtlasInventory(temporary.path() / "missing.plist");
    require(missing.status == atr::InventoryStatus::Retry,
        "missing plist was not retryable");

    auto binaryPath = temporary.path() / "binary.plist";
    writeFile(binaryPath, "bplist00\x00\x01\x02");
    auto binary = atr::readAtlasInventory(binaryPath);
    require(binary.status == atr::InventoryStatus::Unsupported,
        "binary plist was not reported as unsupported: status="
            + std::to_string(static_cast<int>(binary.status))
            + " message=" + binary.message);
}

void testWorkerSuccessAndClear() {
    TemporaryDirectory temporary;
    auto path = temporary.path() / "worker.plist";
    writeFile(path, format3Document());

    atr::AtlasInventoryWorker worker;
    require(worker.request(path, 42), "worker rejected a valid request");
    std::optional<atr::InventoryWorkResult> ready;
    auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!ready && std::chrono::steady_clock::now() < deadline) {
        ready = worker.takeReady();
        std::this_thread::sleep_for(2ms);
    }
    require(ready.has_value(), "worker did not publish a result");
    require(ready->generation == 42 && ready->path == path,
        "worker result identity was not retained");
    require(ready->document.status == atr::InventoryStatus::Ready,
        "worker result document was not ready");

    auto missingPath = temporary.path() / "missing.png";
    require(worker.requestVersions({path, missingPath}, 44),
        "worker rejected a version batch request");
    std::optional<atr::InventoryWorkResult> versions;
    deadline = std::chrono::steady_clock::now() + 2s;
    while (!versions && std::chrono::steady_clock::now() < deadline) {
        versions = worker.takeReady();
        std::this_thread::sleep_for(2ms);
    }
    require(versions.has_value(), "worker did not publish a version batch");
    require(versions->kind == atr::InventoryWorkResult::Kind::Versions
        && versions->generation == 44 && versions->versions.size() == 2,
        "worker version batch identity was not retained");
    require(versions->versions[0].first == path
        && versions->versions[0].second.exists,
        "worker did not capture the existing file version");
    require(versions->versions[1].first == missingPath
        && !versions->versions[1].second.exists,
        "worker did not report the missing file version");

    require(worker.request(path, 43), "worker rejected a second request");
    worker.clear();
    std::this_thread::sleep_for(100ms);
    require(!worker.takeReady().has_value(), "clear allowed an old result to publish");
}

} // namespace

int main() {
    try {
        testFormat3FramesAndAliases();
        std::cout << "PASS: format 3 frames and aliases\n";
        testMetadataFallbacks();
        std::cout << "PASS: metadata fallbacks\n";
        testLegacyFormats();
        std::cout << "PASS: legacy formats 0-2\n";
        testNotAtlasAndMalformed();
        std::cout << "PASS: not-atlas, malformed, missing, and binary handling\n";
        testWorkerSuccessAndClear();
        std::cout << "PASS: worker success and cancellation\n";
        return 0;
    } catch (std::exception const& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
