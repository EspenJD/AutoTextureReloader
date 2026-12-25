// Tests for everything which does not need the game: file keys, the pointer
// map, plist parsing, image decoding, the directory watcher and the worker.

#include "AtlasDocument.hpp"
#include "DirectoryWatcher.hpp"
#include "FileKey.hpp"
#include "FileRead.hpp"
#include "ImageDecoder.hpp"
#include "PointerMap.hpp"
#include "ReloadWorker.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>

#include <psapi.h>
#include <winioctl.h>

namespace {
using namespace std::chrono_literals;
using namespace atr;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

void require(bool condition, std::string const& message) {
    if (!condition) throw std::runtime_error(message);
}

struct TemporaryDirectory {
    fs::path path;
    TemporaryDirectory() {
        static unsigned count = 0;
        path = fs::temp_directory_path() / ("atr-core-tests-" + std::to_string(GetCurrentProcessId())
            + "-" + std::to_string(++count));
        fs::create_directories(path);
    }
    ~TemporaryDirectory() { std::error_code ignored; fs::remove_all(path, ignored); }
};

void write(fs::path const& path, std::string_view text) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(text.data(), static_cast<std::streamsize>(text.size()));
    output.close();
    if (!output) throw std::runtime_error("cannot write " + path.string());
}

// ---- PNG files -------------------------------------------------------------

using Pixels = std::vector<unsigned char>;

Pixels pattern(unsigned width, unsigned height, unsigned seed = 0) {
    Pixels pixels(std::size_t(width) * height * 4);
    for (std::size_t i = 0; i < pixels.size(); ++i) pixels[i] = static_cast<unsigned char>((i * 31 + i / 97 + seed) & 255);
    return pixels;
}

void appendBig(std::string& out, std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) out += static_cast<char>(value >> shift);
}

void appendChunk(std::string& out, std::string_view type, std::string const& data) {
    appendBig(out, static_cast<std::uint32_t>(data.size()));
    auto const start = out.size();
    out += type;
    out += data;
    std::uint32_t crc = ~0u;
    for (auto i = start; i < out.size(); ++i) {
        crc ^= static_cast<unsigned char>(out[i]);
        for (int bit = 0; bit < 8; ++bit) crc = crc >> 1 ^ (crc & 1 ? 0xEDB88320u : 0);
    }
    appendBig(out, ~crc);
}

/** The filtered value of one byte, as described by the PNG specification. */
unsigned char filtered(unsigned type, Pixels const& pixels, unsigned width, unsigned x, unsigned y) {
    auto const at = [&](int column, int row) { return column < 0 || row < 0 ? 0 : int(pixels[std::size_t(row) * width * 4 + column]); };
    int const column = static_cast<int>(x), row = static_cast<int>(y);
    int const a = at(column - 4, row), b = at(column, row - 1), c = at(column - 4, row - 1);
    int const estimate = a + b - c, pa = std::abs(estimate - a), pb = std::abs(estimate - b), pc = std::abs(estimate - c);
    int const predicted[] = {0, a, b, (a + b) / 2, pa <= pb && pa <= pc ? a : pb <= pc ? b : c};
    return static_cast<unsigned char>(at(column, row) - predicted[type]);
}

/** An RGBA PNG with any filtered rows, which are not compressed. */
std::string pngOf(std::string const& raw, unsigned width, unsigned height, std::size_t chunk = ~std::size_t(0), bool interlaced = false) {
    std::string deflated = "\x78\x01";
    for (std::size_t at = 0; at < raw.size();) {
        auto const size = std::min<std::size_t>(raw.size() - at, 65535);
        deflated += static_cast<char>(at + size == raw.size());
        for (auto const word : {unsigned(size), ~unsigned(size)}) {
            deflated += static_cast<char>(word);
            deflated += static_cast<char>(word >> 8);
        }
        deflated.append(raw, at, size);
        at += size;
    }
    std::uint32_t a = 1, b = 0;
    for (unsigned char const c : raw) { a = (a + c) % 65521; b = (b + a) % 65521; }
    appendBig(deflated, b << 16 | a);

    std::string header;
    appendBig(header, width);
    appendBig(header, height);
    header += std::string("\x08\x06\x00\x00", 4);
    header += static_cast<char>(interlaced);
    std::string file("\x89PNG\r\n\x1a\n", 8);
    appendChunk(file, "IHDR", header);
    for (std::size_t at = 0; at < deflated.size(); at += std::min(chunk, deflated.size() - at))
        appendChunk(file, "IDAT", deflated.substr(at, chunk));
    appendChunk(file, "IEND", "");
    return file;
}

/** The PNG of an image. filterOf chooses each row's filter, and chunk the size of its data chunks. */
std::string png(Pixels const& pixels, unsigned width, unsigned height,
    std::function<unsigned(unsigned)> const& filterOf = {}, std::size_t chunk = ~std::size_t(0)) {
    std::string raw;
    for (unsigned y = 0; y < height; ++y) {
        auto const filter = filterOf ? filterOf(y) : 0;
        raw += static_cast<char>(filter);
        if (filter) for (unsigned x = 0; x < width * 4; ++x) raw += static_cast<char>(filtered(filter, pixels, width, x, y));
        else raw.append(reinterpret_cast<char const*>(pixels.data()) + std::size_t(y) * width * 4, std::size_t(width) * 4);
    }
    return pngOf(raw, width, height, chunk);
}

// ---- Plists ----------------------------------------------------------------

std::string frame3(std::string const& name, int x, int y, int width, int height, std::string const& extra = "") {
    auto const size = "{" + std::to_string(width) + "," + std::to_string(height) + "}";
    return "<key>" + name + "</key><dict>" + extra
        + "<key>spriteOffset</key><string>{1,-2.5}</string>"
          "<key>spriteSize</key><string>" + size + "</string>"
          "<key>spriteSourceSize</key><string>{40,50}</string>"
          "<key>textureRect</key><string>{{" + std::to_string(x) + "," + std::to_string(y) + "}," + size + "}</string>"
          "<key>textureRotated</key><false/></dict>";
}

std::string plist(std::string const& frames, int format = 3,
    std::string const& metadata = "<key>textureFileName</key><string>sheet.png</string>") {
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple Computer//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n<dict>\n<key>frames</key>\n<dict>" + frames + "</dict>\n"
        "<key>metadata</key><dict><key>format</key><integer>" + std::to_string(format) + "</integer>"
        + metadata + "</dict>\n</dict>\n</plist>\n";
}

std::shared_ptr<AtlasDocument const> parsed(std::string const& text) {
    auto result = parseAtlas(text);
    require(result.status == ParseStatus::Ok, "plist was rejected: " + result.message);
    return result.document;
}

// ---- Tests -----------------------------------------------------------------

void testPointerMap() {
    PointerMap<std::uint32_t> map;
    std::unordered_map<void const*, std::uint32_t> reference;
    std::mt19937 random(7);
    // Few distinct addresses, so that insertions and removals often collide.
    auto const key = [&] { return reinterpret_cast<void const*>(std::uintptr_t(0x10000 + (random() % 3000) * 16)); };
    for (unsigned step = 0; step < 300'000; ++step) {
        auto const address = key();
        if (random() % 5 < 3) {
            auto const [value, added] = map.insert(address);
            require(added == !reference.contains(address), "insert() misreported whether a key is new");
            if (added) require(*value == 0, "a new value is not zero");
            else require(*value == reference[address], "insert() lost a value");
            *value = reference[address] = step;
        } else {
            std::uint32_t removed = 0;
            auto const erased = map.erase(address, [&](std::uint32_t value) { removed = value; });
            auto const expected = reference.find(address);
            require(erased == (expected != reference.end()), "erase() misreported whether a key existed");
            if (erased) { require(removed == expected->second, "erase() passed a wrong value"); reference.erase(expected); }
        }
        auto const other = key();
        auto const found = map.find(other);
        auto const expected = reference.find(other);
        require((found != nullptr) == (expected != reference.end()) && (!found || *found == expected->second), "find() is wrong");
    }
    std::size_t visited = 0;
    map.forEach([&](void const* address, std::uint32_t value) { ++visited; require(reference.at(address) == value, "forEach() is wrong"); });
    require(visited == reference.size() && map.size() == reference.size(), "sizes differ");
    require(!map.find(nullptr) && !map.erase(nullptr), "null was found");

    // Shrinking keeps every value, and only happens when most of the memory is unused.
    auto const full = map.capacity();
    map.shrink();
    require(map.capacity() == full, "a map in use was shrunk");
    for (std::size_t left : {200u, 20u, 0u}) {
        while (reference.size() > left) { map.erase(reference.begin()->first); reference.erase(reference.begin()); }
        map.shrink();
        require(map.size() == left && map.capacity() < std::max<std::size_t>(256, left * 32), "a map was not shrunk");
        for (auto const& [address, value] : reference) require(map.find(address) && *map.find(address) == value, "shrink() lost a value");
        require(!map.find(&map), "shrink() invented a value");
    }
    for (std::uint32_t i = 1; i <= 1000; ++i) *map.insert(reinterpret_cast<void const*>(std::uintptr_t(i * 64))).first = i;
    for (std::uint32_t i = 1; i <= 1000; ++i) require(*map.find(reinterpret_cast<void const*>(std::uintptr_t(i * 64))) == i, "a map cannot grow after shrinking");
}

void testFileKeys() {
    require(fileKey(L"C:/Game/Resources/../Resources/Sheet-HD.PNG") == L"c:\\game\\resources\\sheet-hd.png", "path was not normalized");
    require(fileKey(L"C:\\\u00C6\u00D8\u00C5.png") == L"c:\\\u00E6\u00F8\u00E5.png", "non-ASCII letters were not folded");
    // The game uses the ANSI code page of Windows, and mods use UTF-8.
    require(decodePath("C:/Sp\xC3\xA5r/a.png") == L"C:/Sp\u00E5r/a.png", "a UTF-8 path was decoded wrongly");
    if (GetACP() == 1252) require(decodePath("C:/Sp\xE5r/a.png") == L"C:/Sp\u00E5r/a.png"
        && encodePath(L"C:/Sp\u00E5r/a.png") == "C:/Sp\xE5r/a.png", "an ANSI path was not understood");
    require(decodePath("").empty() && encodePath("").empty(), "empty paths");
    // Windows would turn the first into "a.png" and the second into "?.png".
    if (GetACP() == 1252) require(encodePath(L"C:/\u0101.png").empty() && encodePath(L"C:/\u65E5.png").empty(),
        "a path was replaced by that of another file");
    require(isImageKey(L"a.png") && isImageKey(L"a.jpeg") && !isImageKey(L"a.png.tmp"), "image extensions");
    require(isInside(L"c:\\a\\b.png", L"c:\\a") && !isInside(L"c:\\ab\\b.png", L"c:\\a") && !isInside(L"c:\\a", L"c:\\a"), "isInside");
}

void testAtlasFormats() {
    auto const text = plist(frame3("hero.png", 0, 0, 32, 30, "<key>aliases</key><array><string>champion</string></array>")
        + frame3("a &amp; b&#x2764;.png", 32, 4, 16, 18));
    auto const document = parsed(text);
    require(document->frames().size() == 2 && document->textureName() == "sheet.png", "format 3 contents");
    require(document->requiredWidth() == 48 && document->requiredHeight() == 30, "required size");
    auto const hero = document->find("hero.png");
    require(hero && hero->geometry == FrameGeometry{0, 0, 32, 30, 1, -2.5f, 40, 50, false}, "format 3 geometry");
    require(document->find("a & b\xE2\x9D\xA4.png") && !document->find("champion") && !document->find(""), "names");
    require(document->aliases().size() == 1 && document->name(document->aliases()[0]) == "champion"
        && &document->frames()[document->aliases()[0].frame] == hero, "alias");

    auto const legacy = [](std::string const& frame, int format) {
        return parsed(plist("<key>old.png</key><dict>" + frame + "</dict>", format, ""))->frames().at(0).geometry;
    };
    require(legacy("<key>x</key><integer>3</integer><key>y</key><integer>4</integer><key>width</key><integer>8</integer>"
        "<key>height</key><integer>9</integer><key>offsetX</key><real>1</real><key>offsetY</key><real>2</real>"
        "<key>originalWidth</key><integer>-20</integer><key>originalHeight</key><integer>21</integer>", 0)
        == FrameGeometry{3, 4, 8, 9, 1, 2, 20, 21, false}, "format 0 geometry");
    std::string const sizes = "<key>x</key><integer>3</integer><key>y</key><integer>4</integer><key>width</key><integer>8</integer>"
        "<key>height</key><integer>9</integer><key>offsetX</key><real>0</real><key>offsetY</key><real>0</real>";
    require(legacy(sizes + "<key>originalWidth</key><real>40.75</real><key>originalHeight</key><real>50.5</real>", 0)
        == FrameGeometry{3, 4, 8, 9, 0, 0, 40, 50, false}, "format 0 with fractional sizes");
    require(legacy(sizes, 0) == FrameGeometry{3, 4, 8, 9, 0, 0, 0, 0, false}, "format 0 without original sizes");
    std::string const both = "<key>frame</key><string>{{3,4},{8,9}}</string><key>offset</key><string>{1,2}</string>"
        "<key>sourceSize</key><string>{20,21}</string>";
    require(legacy(both, 1) == FrameGeometry{3, 4, 8, 9, 1, 2, 20, 21, false}, "format 1 geometry");
    require(legacy(both + "<key>rotated</key><true/>", 2) == FrameGeometry{3, 4, 8, 9, 1, 2, 20, 21, true}, "format 2 geometry");
    // The game only takes three texts for false.
    for (auto const& [value, expected] : {std::pair{"1", true}, {"true", true}, {"NO", true}, {"0", false}, {"false", false}, {"", false}})
        require(legacy(both + "<key>rotated</key><string>" + value + "</string>", 2).rotated == expected, std::string("rotated as ") + value);
    require(legacy("<key>frame</key><string>{{1e-50,+4},{8,9}}</string><key>offset</key><string>{-1e-100,2}</string>"
        "<key>sourceSize</key><string>{20,21}</string>", 1) == FrameGeometry{0, 4, 8, 9, 0, 2, 20, 21, false}, "tiny numbers");
    // A repeated name replaces the earlier frame, which then needs no room.
    require(parsed(plist(frame3("twice", 0, 0, 5000, 5000) + frame3("twice", 0, 0, 10, 12)))->requiredWidth() == 10, "a replaced frame counts");
    // A rotated frame occupies its transposed size in the sheet.
    auto const rotated = parsed(plist("<key>old.png</key><dict>" + both + "<key>rotated</key><true/></dict>", 2, ""));
    require(rotated->requiredWidth() == 12 && rotated->requiredHeight() == 12, "rotated extent");
}

void testAtlasProblems() {
    auto const text = plist(frame3("one.png", 0, 0, 8, 8) + frame3("two.png", 8, 0, 8, 8));
    // Every half-written version must be recognized, wherever it was cut off.
    auto const complete = text.rfind('>') + 1;
    for (std::size_t size = 0; size < complete; ++size) {
        auto const status = parseAtlas(std::string_view(text).substr(0, size)).status;
        require(status == ParseStatus::Incomplete, "a plist cut off after " + std::to_string(size) + " bytes was not retried");
    }
    // Some programs reserve the space first and then fill it.
    auto reserved = text;
    std::fill(reserved.begin() + 300, reserved.end(), '\0');
    require(parseAtlas(reserved).status == ParseStatus::Incomplete, "unwritten data was accepted");

    auto const particles = "<plist version=\"1.0\"><dict><key>angle</key><real>90</real><key>nested</key><array><dict/></array></dict></plist>";
    require(parseAtlas(particles).status == ParseStatus::NotAtlas, "a particle plist was taken for an atlas");
    require(parseAtlas("bplist00\x01\x02").status == ParseStatus::Invalid, "a binary plist was not rejected");
    require(parseAtlas(plist("", 7)).status == ParseStatus::Invalid, "an unknown format was accepted");
    auto broken = text;
    broken.replace(broken.find("{{8,0}"), 6, "{{8;0}");
    auto const result = parseAtlas(broken);
    require(result.status == ParseStatus::Invalid && result.message.contains("two.png"), "a broken rectangle was not reported: " + result.message);

    require(parsed(plist(frame3("a", 0, 0, 8, 8), 3, ""))->textureName().empty(), "a texture name was invented");
    // The game ignores this one, and would look for sheet.png instead.
    require(parsed(plist(frame3("a", 0, 0, 8, 8), 3, "<key>realTextureFileName</key><string>real.png</string>"))->textureName().empty(), "realTextureFileName");
    require(parsed("\xEF\xBB\xBF<!-- edited -->" + text)->frames().size() == 2, "a byte order mark or comment was rejected");
    require(parseAtlas("<!-->" + text).status == ParseStatus::Incomplete, "an unfinished comment was accepted");
    auto const signs = parseAtlas(plist("<key>a</key><dict><key>frame</key><string>{{+-1,0},{8,8}}</string><key>offset</key><string>{0,0}</string>"
        "<key>sourceSize</key><string>{8,8}</string></dict>", 1));
    require(signs.status == ParseStatus::Invalid, "a number with two signs was accepted");
}

void testUnusualXml() {
    auto const status = [](std::string const& text) { return parseAtlas(text).status; };
    auto const frames = frame3("a", 0, 0, 8, 8);
    auto const named = [&](std::string const& value) { return parsed(plist(frames, 3, "<key>textureFileName</key><string>" + value + "</string>"))->textureName(); };
    require(named("she<!-- </string> -->et.png") == "sheet.png", "a comment inside of a text");
    require(named("<![CDATA[a&b<c>.png]]>!") == "a&b<c>.png!", "a CDATA section");
    require(named("&#230;&#xE6;&#256;&#x1F600;&lt;&gt;&quot;&apos;") == "\xC3\xA6\xC3\xA6\xC4\x80\xF0\x9F\x98\x80<>\"'", "character references");
    for (std::string const wrong : {"&#xD800;", "&#0;", "&#x110000;", "&#12x;", "&unknown;", "&amp"})
        require(status(plist(frames, 3, "<key>textureFileName</key><string>" + wrong + "</string>")) == ParseStatus::Incomplete, wrong + " was accepted");

    // Values which are of no interest still have to be well formed.
    auto const extra = [&](std::string const& value) { return plist(frames, 3, "<key>other</key>" + value); };
    for (std::string const fine : {"<array><!-- </array> --><string>x</string></array>", "<string><![CDATA[</string>]]></string>",
             "<string><?x </string> ?></string>", "<a b='</a>' c=\">\"><d/></a>", "<dict/>"})
        require(status(extra(fine)) == ParseStatus::Ok, fine + " was refused");
    for (std::string const wrong : {"<array><dict></array></dict>", "<string>x</key>", "<array><b><c></b></array>", "<a <b/>"})
        require(status(extra(wrong)) == ParseStatus::Incomplete, wrong + " was accepted");
    std::string deep;
    for (int i = 0; i < 200'000; ++i) deep += "<array>";
    require(status(extra(deep)) == ParseStatus::Incomplete, "endless nesting was accepted");
    require(status(extra("<string>" + std::string(3, '\0') + "</string>")) == ParseStatus::Incomplete, "unwritten data inside of a value was accepted");

    auto const text = plist(frames);
    auto declared = text;
    declared.replace(declared.find("<!DOCTYPE"), declared.find('>', declared.find("<!DOCTYPE")) + 1 - declared.find("<!DOCTYPE"),
        "<!DOCTYPE plist [ <!ENTITY a \"]>\"> ]>");
    require(status(declared) == ParseStatus::Ok, "a DOCTYPE with declarations was refused");
    auto unmatched = text;
    unmatched.replace(unmatched.find("</string>"), 9, "</strong>");
    require(status(unmatched) == ParseStatus::Incomplete, "another closing name was accepted");
    require(status(text + "<!-- end -->\n") == ParseStatus::Ok && status(text + "<plist/>") == ParseStatus::Incomplete
        && status(text + "x") == ParseStatus::Incomplete, "the end of the file");
}

void testUnusualAtlases() {
    auto const status = [](std::string const& text) { return parseAtlas(text).status; };
    auto const old = [](std::string const& frame, std::string const& offset = "{0,0}", int format = 1, std::string const& more = "") {
        return plist("<key>a</key><dict><key>frame</key><string>" + frame + "</string><key>offset</key><string>" + offset
            + "</string><key>sourceSize</key><string>{8,8}</string>" + more + "</dict>", format);
    };
    require(parsed(old(" { { 1 , 2 } , { 3 , 4 } } "))->frames()[0].geometry == FrameGeometry{1, 2, 3, 4, 0, 0, 8, 8, false}, "spaces between numbers");
    for (std::string const wrong : {"{{1,2},{3,4}}}", "{{1,2},{3,4}", "{{inf,0},{8,8}}", "{{nan,0},{8,8}}", "{{0,0},{-8,8}}", "{{0,0},{8,-8}}", "{{-1,0},{8,8}}", "{{1e99,0},{8,8}}", ""})
        require(status(old(wrong)) == ParseStatus::Invalid, "\"" + wrong + "\" was accepted as a frame");
    require(status(old("{{0,0},{8,8}}", "{1,2}x")) == ParseStatus::Invalid, "text after an offset was accepted");
    require(!parsed(old("{{0,0},{8,8}}", "{0,0}", 1, "<key>rotated</key><true/>"))->frames()[0].geometry.rotated, "format 1 has no rotation");
    auto const oldest = [&](std::string const& x) {
        std::string values = "<key>x</key><integer>" + x + "</integer>";
        for (std::string const key : {"y", "width", "height", "offsetX", "offsetY", "originalWidth", "originalHeight"})
            values += "<key>" + key + "</key><integer>4</integer>";
        return status(plist("<key>a</key><dict>" + values + "</dict>", 0));
    };
    require(oldest("3") == ParseStatus::Ok && oldest("3x") == ParseStatus::Invalid, "3x was accepted as a number");
    require(status(plist(frame3("", 0, 0, 8, 8))) == ParseStatus::Invalid, "a frame without a name was accepted");
    auto fraction = old("{{0,0},{8,8}}", "{0,0}", 2);
    fraction.replace(fraction.find("<integer>2<"), 11, "<integer>2.5<");
    require(status(fraction) == ParseStatus::Invalid, "format 2.5 was accepted");

    // The metadata can come first, and other values can look like it.
    auto misleading = old("{{1,2},{3,4}}");
    misleading.insert(misleading.rfind("</dict>"), "<key>other</key><dict><key>format</key><integer>3</integer></dict>");
    require(parsed(misleading)->frames()[0].geometry.width == 3, "the format was taken from another dictionary");

    std::string const alias = "<key>aliases</key><array><string>x</string><string></string><string>b</string></array>";
    // The repeated frame moves the ones after it to other positions.
    auto const aliased = parsed(plist(frame3("twice", 0, 0, 8, 8) + frame3("twice", 0, 0, 8, 8) + frame3("a", 8, 0, 8, 8, alias) + frame3("b", 16, 0, 8, 8)));
    require(aliased->frames().size() == 3 && aliased->aliases().size() == 1 && aliased->name(aliased->aliases()[0]) == "x"
        && &aliased->frames()[aliased->aliases()[0].frame] == aliased->find("a"), "an alias of a frame after a repeated one");
    require(parsed(plist(frame3("a", 0, 0, 8, 8) + frame3("empty", 5000, 5000, 0, 0)))->requiredWidth() == 8, "an empty frame needs room");
}

void testAtlasChanges() {
    auto const names = [](AtlasDocument const& document, std::vector<std::uint32_t> const& indices) {
        std::set<std::string> result;
        for (auto const index : indices) result.emplace(document.name(document.frames().at(index)));
        return result;
    };
    std::string const alias = "<key>aliases</key><array><string>x</string></array>";
    auto const before = parsed(plist(frame3("same", 0, 0, 8, 8) + frame3("moved", 8, 0, 8, 8) + frame3("gone", 16, 0, 8, 8)));
    auto const after = parsed(plist(frame3("new", 24, 0, 8, 8) + frame3("moved", 9, 0, 8, 8) + frame3("same", 0, 0, 8, 8)));
    auto const changes = compareAtlases(*before, *after);
    require(names(*after, changes.changed) == std::set<std::string>{"moved", "new"}, "changed frames");
    require(names(*before, changes.removed) == std::set<std::string>{"gone"}, "removed frames");
    require(!changes.aliases && compareAtlases(*after, *after).empty(), "unchanged plist");
    auto const aliased = parsed(plist(frame3("same", 0, 0, 8, 8, alias) + frame3("moved", 8, 0, 8, 8) + frame3("gone", 16, 0, 8, 8)));
    auto const retargeted = parsed(plist(frame3("same", 0, 0, 8, 8) + frame3("moved", 8, 0, 8, 8, alias) + frame3("gone", 16, 0, 8, 8)));
    require(compareAtlases(*before, *aliased).aliases && compareAtlases(*aliased, *retargeted).aliases
        && !compareAtlases(*aliased, *aliased).aliases, "alias changes");
}

void testDecoding() {
    ImageDecoder decoder;
    DecodedImage image;
    // Every combination of color and alpha.
    Pixels pixels(256 * 256 * 4);
    for (unsigned i = 0; i < 256 * 256; ++i) {
        pixels[i * 4] = pixels[i * 4 + 1] = static_cast<unsigned char>(i);
        pixels[i * 4 + 2] = static_cast<unsigned char>(255 - (i & 255));
        pixels[i * 4 + 3] = static_cast<unsigned char>(i >> 8);
    }
    auto const file = png(pixels, 256, 256);
    require(decoder.decode(file, false, 4096, image).status == DecodeStatus::Ok, "a valid PNG was rejected");
    require(image.width == 256 && image.height == 256 && !std::memcmp(image.pixels.get(), pixels.data(), pixels.size()), "straight alpha pixels");
    auto const memory = image.pixels.get();
    require(decoder.decode(file, true, 4096, image).status == DecodeStatus::Ok && image.pixels.get() == memory, "the buffer was not reused");
    for (unsigned i = 0; i < 256 * 256 * 4; ++i) {
        auto const alpha = pixels[i | 3];
        auto const expected = (i & 3) == 3 ? alpha : (pixels[i] * (alpha + 1)) >> 8;
        require(image.pixels[i] == expected, "premultiplied pixel " + std::to_string(i / 4));
    }
    require(decoder.decode(file, false, 128, image).status == DecodeStatus::Invalid, "an oversized image was accepted");
    require(decoder.decode(pngOf("", 16000, 16000), false, 65536, image).status == DecodeStatus::Invalid, "an image which needs a gigabyte was accepted");
    // The rest of a row, after the groups of four pixels.
    auto const narrow = pattern(7, 3);
    require(decoder.decode(png(narrow, 7, 3), true, 4096, image).status == DecodeStatus::Ok, "narrow image");
    for (std::size_t i = 0; i < narrow.size(); ++i)
        require(image.pixels[i] == ((i & 3) == 3 ? narrow[i] : (narrow[i] * (narrow[i | 3] + 1)) >> 8), "premultiplied pixel of a narrow image");
    // A JPEG whose thumbnail is complete before the picture itself.
    using namespace std::string_literals;
    auto const start = "\xFF\xD8\xFF\xE1\x00\x0A" "ab\xFF\xD8xx\xFF\xD9\xFF\xDA\x00\x04" "cd" "p\xFF\x00p\xFF\xD0p"s;
    require(!isCompleteImage(start), "a JPEG was complete after its thumbnail");
    require(!isCompleteImage(start + "\xFF\xC4\x00\x08" "ab"s), "a JPEG was complete inside a segment");
    require(isCompleteImage(start + "\xFF\xD9"s), "a complete JPEG was refused");
    require(isCompleteImage(start + "\xFF\xD9" "appended"s), "a JPEG with appended data was refused");
    require(decoder.decode("this is not an image", false, 4096, image).status != DecodeStatus::Ok, "text was accepted as an image");

    auto const small = png(pattern(9, 5), 9, 5);
    for (std::size_t size = 0; size < small.size(); ++size)
        require(decoder.decode(small.substr(0, size), false, 4096, image).status == DecodeStatus::Incomplete,
            "a PNG cut off after " + std::to_string(size) + " bytes was not retried");
    require(decoder.decode(small, false, 4096, image).status == DecodeStatus::Ok && image.width == 9 && image.height == 5, "small image");
}

void testPngFilters() {
    ImageDecoder decoder;
    DecodedImage image;
    std::mt19937 random(5);
    auto const check = [&](unsigned width, unsigned height, std::function<unsigned(unsigned)> const& filterOf) {
        Pixels pixels(std::size_t(width) * height * 4);
        for (auto& value : pixels) value = static_cast<unsigned char>(random() % 3 ? random() : 255);
        auto const file = png(pixels, width, height, filterOf, 1 + random() % 500);
        auto const what = "a " + std::to_string(width) + "x" + std::to_string(height) + " PNG was decoded wrongly";
        require(decoder.decode(file, false, 4096, image).status == DecodeStatus::Ok
            && !std::memcmp(image.pixels.get(), pixels.data(), pixels.size()), what);
        require(decoder.decode(file, true, 4096, image).status == DecodeStatus::Ok, what);
        for (std::size_t i = 0; i < pixels.size(); ++i)
            require(image.pixels[i] == ((i & 3) == 3 ? pixels[i] : (pixels[i] * (pixels[i | 3] + 1)) >> 8), what + ", premultiplied");
    };
    // Up to eight rows are decoded together, and the rest one by one.
    for (unsigned filter = 0; filter <= 4; ++filter) for (auto const width : {1u, 2u, 3u, 4u, 5u, 7u, 8u, 9u, 67u})
        for (auto const height : {1u, 3u, 4u, 5u, 8u, 12u, 15u, 17u}) check(width, height, [=](unsigned) { return filter; });
    for (unsigned round = 0; round < 300; ++round) check(1 + random() % 40, 1 + random() % 40, [&](unsigned) { return random() % 5; });

    // Corrupted data must never turn into wrong pixels. A few bits are unused.
    auto const pixels = pattern(6, 6);
    auto const file = png(pixels, 6, 6, [](unsigned y) { return y % 5; });
    for (auto at = file.find("IDAT") + 4; at < file.find("IEND") - 8; ++at) {
        auto damaged = file;
        damaged[at] ^= 0x10;
        require(decoder.decode(damaged, false, 4096, image).status == DecodeStatus::Incomplete
            || !std::memcmp(image.pixels.get(), pixels.data(), pixels.size()), "a damaged PNG was accepted");
    }
    require(decoder.decode(png(pixels, 6, 6, [](unsigned y) { return y == 3 ? 4u : 0u; }), false, 4096, image).status == DecodeStatus::Ok, "single filter");
    // Another color type takes the other path: a 1x1 gray PNG.
    auto const grayPng = [](std::string const& extra) {
        std::string gray("\x89PNG\r\n\x1a\n", 8);
        appendChunk(gray, "IHDR", std::string("\0\0\0\1\0\0\0\1\x08\0\0\0\0", 13));
        if (!extra.empty()) appendChunk(gray, extra, "data");
        appendChunk(gray, "IDAT", std::string("\x78\x01\x01\x02\x00\xFD\xFF\x00\x80\x00\x82\x00\x81", 13));
        appendChunk(gray, "IEND", "");
        return gray;
    };
    auto const gray = grayPng("");
    require(decoder.decode(gray, false, 4096, image).status == DecodeStatus::Ok && image.width == 1
        && image.pixels[0] == 0x80 && image.pixels[2] == 0x80 && image.pixels[3] == 0xFF, "a gray PNG was decoded wrongly");
    // Windows would show most of these, but the game does not load them.
    for (auto at = gray.find("IHDR"); at < gray.size(); ++at) for (int bit = 0; bit < 8; ++bit) {
        auto damaged = gray;
        damaged[at] ^= static_cast<char>(1 << bit);
        auto const status = decoder.decode(damaged, false, 4096, image).status;
        require(status != DecodeStatus::Ok, "a gray PNG with a wrong bit at " + std::to_string(at) + " was accepted");
    }
    require(decoder.decode(grayPng("teSt"), false, 4096, image).status == DecodeStatus::Ok, "an optional unknown chunk was refused");
    require(decoder.decode(grayPng("TeSt"), false, 4096, image).status != DecodeStatus::Ok, "a required unknown chunk was ignored");

    require(decoder.decode(grayPng("1eSt"), false, 4096, image).status != DecodeStatus::Ok, "a chunk without a proper name was accepted");
    DecodedImage unused;
    require(decoder.decode(gray, false, 0, unused).status == DecodeStatus::Invalid, "an oversized gray image was accepted");

    // Complete files whose contents make no sense, some of them in rows which are decoded together.
    std::string const row(8, 'x');
    for (int bad = 0; bad < 14; ++bad) {
        std::string raw;
        for (int y = 0; y < 14; ++y) raw += (y == bad ? '\x05' : '\x01') + row;
        require(decoder.decode(pngOf(raw, 2, 14), false, 4096, image).status == DecodeStatus::Incomplete, "an unknown filter was accepted");
    }
    require(decoder.decode(pngOf('\0' + row, 2, 2), false, 4096, image).status == DecodeStatus::Incomplete, "a missing row was not noticed");
    // An interlaced image has other rows: here each pixel is one.
    using namespace std::string_literals;
    require(decoder.decode(pngOf("\0abcd\0efgh"s, 2, 1, 100, true), false, 4096, image).status == DecodeStatus::Ok
        && !std::memcmp(image.pixels.get(), "abcdefgh", 8), "an interlaced image was decoded wrongly");
    require(decoder.decode(pngOf("\0abcd\0efgh\0ijkl\0mnop"s, 1, 4, 100, true), false, 4096, image).status == DecodeStatus::Ok
        && !std::memcmp(image.pixels.get(), "abcdijklefghmnop", 16), "an interlaced image was decoded in the wrong order");

    // An animated image has more chunks, and its first picture is an ordinary image.
    auto const first = pattern(7, 3);
    std::string animated = png(first, 7, 3);
    std::string control, more;
    appendChunk(control, "acTL", "\0\0\0\2\0\0\0\0"s);
    appendChunk(more, "fdAT", "\0\0\0\1 other pixels"s);
    animated.insert(animated.size() - 12, more).insert(33, control);
    require(decoder.decode(animated, false, 4096, image).status == DecodeStatus::Ok
        && !std::memcmp(image.pixels.get(), first.data(), first.size()), "an animated image was decoded wrongly");

    // One row more than the header announces.
    auto surplus = png(pattern(6, 7), 6, 7), expected = png(pattern(6, 6), 6, 6);
    std::string header = surplus.substr(16, 13), fixed("\x89PNG\r\n\x1a\n", 8);
    header[7] = 6;
    appendChunk(fixed, "IHDR", header);
    fixed += surplus.substr(33);
    require(decoder.decode(fixed, false, 4096, image).status == DecodeStatus::Ok && image.height == 6
        && !std::memcmp(image.pixels.get(), pattern(6, 6).data(), 6 * 6 * 4), "data after the last row was not ignored");

    std::string_view const jpeg = "\xFF\xD8\xFF";
    require(unexpectedFormat(L"a\\b.png", jpeg) && unexpectedFormat(L"a\\b.PNG", jpeg) && unexpectedFormat(L"b.jpg", gray)
        && unexpectedFormat(L"b.jpeg", gray), "contents which do not match the name were accepted");
    require(!unexpectedFormat(L"b.png", gray) && !unexpectedFormat(L"b.jpg", jpeg) && !unexpectedFormat(L"b.png", ""), "matching contents were refused");
}

/** The same without AVX2, which some computers lack. */
void testOlderComputers() {
    struct Restore {
        bool before = std::exchange(usesAvx2(), false);
        ~Restore() { usesAvx2() = before; }
    } const restore;
    testDecoding();
    testPngFilters();
}

std::size_t privateMemory() {
    PROCESS_MEMORY_COUNTERS_EX counters{};
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters));
    return counters.PrivateUsage;
}

void testReleasedMemory() {
    // Several data chunks have to be put together first, which takes a buffer as large as the file.
    auto const file = png(pattern(2048, 2048), 2048, 2048, {}, 1 << 20);
    ImageDecoder decoder;
    DecodedImage image;
    require(decoder.decode(file, false, 4096, image).status == DecodeStatus::Ok, "a large PNG");
    auto const before = privateMemory();
    decoder.releaseMemory();
    auto const now = privateMemory();
    require(now + file.size() / 2 < before, "the memory for compressed data was kept: " + std::to_string(before) + " and " + std::to_string(now));
    require(decoder.decode(file, false, 4096, image).status == DecodeStatus::Ok, "a large PNG after releasing memory");
}

void testChangedAreas() {
    std::mt19937 random(3);
    for (auto const& [width, height] : {std::pair{1000u, 700u}, {64u, 64u}, {65u, 1u}, {3u, 300u}, {512u, 512u}}) {
        auto const original = pattern(width, height);
        auto pixels = original;
        auto const before = finishPixels(pixels.data(), width, height, false);
        for (unsigned round = 0; round < 40; ++round) {
            pixels = original;
            for (unsigned count = random() % 6; count--;) {
                auto const x = random() % width, y = random() % height;
                pixels[(std::size_t(y) * width + x) * 4 + random() % 4] ^= static_cast<unsigned char>(1 << random() % 8);
            }
            DecodedImage image;
            image.width = width;
            image.height = height;
            image.pixels = std::make_unique<unsigned char[]>(pixels.size());
            std::memcpy(image.pixels.get(), pixels.data(), pixels.size());
            auto const after = finishPixels(image.pixels.get(), width, height, false);
            auto const areas = changedAreas(before.get(), *after);
            Pixels packed(areaBytes(areas));
            copyAreas(image, areas, packed.data());
            // Applying the areas to the old version must give the new one.
            auto result = original;
            auto source = packed.data();
            for (auto const& area : areas) {
                require(area.width && area.height && area.x + area.width <= width && area.y + area.height <= height, "area outside the image");
                for (unsigned y = 0; y < area.height; ++y, source += area.width * 4)
                    std::memcpy(&result[(std::size_t(area.y + y) * width + area.x) * 4], source, area.width * 4);
            }
            require(result == pixels, "the changed areas do not contain every change");
        }
    }
    // Areas which are next to each other without being one rectangle.
    auto const grid = [](unsigned width, unsigned height, std::set<std::pair<unsigned, unsigned>> const& changed, bool premultiplied = false) {
        Pixels pixels(std::size_t(width) * height * 4, 255);
        for (auto const& [column, row] : changed) pixels[(std::size_t(row) * 64 * width + column * 64) * 4] = 0;
        return finishPixels(pixels.data(), width, height, premultiplied);
    };
    auto const plain = grid(256, 128, {});
    using Areas = std::vector<PixelRect>;
    require(changedAreas(plain.get(), *grid(256, 128, {{0, 0}, {1, 0}, {0, 1}})) == Areas{{0, 0, 128, 64}, {0, 64, 64, 64}}, "areas of different widths");
    require(changedAreas(plain.get(), *grid(256, 128, {{0, 0}, {1, 1}})) == Areas{{0, 0, 64, 64}, {64, 64, 64, 64}}, "areas in different columns");
    require(changedAreas(plain.get(), *grid(256, 128, {{1, 0}, {1, 1}})) == Areas{{64, 0, 64, 128}}, "areas below each other");
    require(changedAreas(plain.get(), *grid(256, 128, {{0, 0}, {2, 0}, {1, 1}, {3, 1}, {0, 1}})) == Areas{{0, 0, 256, 128}}, "many areas");
    require(changedAreas(plain.get(), *grid(255, 128, {})) == Areas{{0, 0, 255, 128}}, "another size with equally many tiles");
    require(changedAreas(plain.get(), *grid(256, 128, {}, true)) == Areas{{0, 0, 256, 128}}, "another kind of alpha");

    Pixels pixels = pattern(1024, 1024);
    auto const before = finishPixels(pixels.data(), 1024, 1024, false);
    pixels[4] ^= 1;
    auto const areas = changedAreas(before.get(), *finishPixels(pixels.data(), 1024, 1024, false));
    require(areas == std::vector<PixelRect>{{0, 0, 64, 64}}, "one changed pixel did not give one tile");
    require(changedAreas(nullptr, *before) == std::vector<PixelRect>{{0, 0, 1024, 1024}}, "unknown contents must be replaced completely");
}

std::vector<FileEvent> collect(DirectoryWatcher& watcher, std::function<bool(std::vector<FileEvent> const&)> const& done,
    std::chrono::milliseconds timeout = 3s) {
    std::vector<FileEvent> events;
    for (auto const deadline = Clock::now() + timeout; Clock::now() < deadline && !done(events);) {
        for (auto& event : watcher.takeChanges()) events.push_back(std::move(event));
        std::this_thread::sleep_for(1ms);
    }
    return events;
}

FileEvent const* eventFor(std::vector<FileEvent> const& events, fs::path const& path) {
    auto const found = std::ranges::find(events, fileKey(path), &FileEvent::key);
    return found == events.end() ? nullptr : &*found;
}

void testWatcher() {
    TemporaryDirectory directory;
    auto const root = directory.path;
    write(root / "existing.png", "AAAA");
    fs::create_directories(root / "old" / "icons");
    write(root / "old" / "icons" / "cube.png", "z");
    // Without rescans, everything here has to come from notifications.
    DirectoryWatcher watcher(root, 1h);
    watcher.waitUntilReady();
    require(collect(watcher, [](auto&) { return false; }, 50ms).empty(), "existing files were reported");

    auto const expect = [&](fs::path const& path, char const* what) {
        auto const events = collect(watcher, [&](auto const& found) { return eventFor(found, path); });
        auto const event = eventFor(events, path);
        require(event, std::string("missed ") + what);
        auto const structural = event->structural;
        collect(watcher, [](auto&) { return false; }, 20ms);
        return structural;
    };
    auto const time = fs::last_write_time(root / "existing.png");
    auto start = Clock::now();
    write(root / "existing.png", "BBBB");
    require(!expect(root / "existing.png", "a modified file"), "a modification was reported as structural");
    require(Clock::now() - start < 200ms, "a modification was reported late");
    // Events tell when they happened, even if nobody asks for a while.
    start = Clock::now();
    write(root / "existing.png", "EEEE");
    std::this_thread::sleep_for(300ms);
    auto const waiting = watcher.takeChanges();
    auto const event = eventFor(waiting, root / "existing.png");
    require(event && event->time >= start && event->time < start + 200ms, "an event has the wrong time");
    write(root / "existing.png", "CCCC");
    fs::last_write_time(root / "existing.png", time);
    expect(root / "existing.png", "a same-size change with a restored time");
    write(root / "new.plist", "x");
    require(expect(root / "new.plist", "a new file"), "a new file was not structural");
    write(root / "temporary.tmp", "DDDD");
    fs::rename(root / "temporary.tmp", root / "existing.png");
    expect(root / "existing.png", "an atomic replacement");
    fs::remove(root / "new.plist");
    require(expect(root / "new.plist", "a deleted file"), "a deletion was not structural");

    write(root / "notes.txt", "unrelated");
    require(collect(watcher, [](auto&) { return false; }, 80ms).empty(), "an unrelated file was reported");

    TemporaryDirectory elsewhere;
    fs::create_directories(elsewhere.path / "pack" / "icons");
    write(elsewhere.path / "pack" / "icons" / "player.png", "x");
    fs::rename(elsewhere.path / "pack", root / "pack");
    auto const inside = root / "pack" / "icons" / "player.png";
    expect(inside, "a file in a directory which was moved in");

    // Swapping whole folders, as when trying out different versions of a pack.
    // The files can have equal sizes and times.
    fs::create_directories(elsewhere.path / "other" / "icons");
    write(elsewhere.path / "other" / "icons" / "player.png", "y");
    fs::last_write_time(elsewhere.path / "other" / "icons" / "player.png", fs::last_write_time(inside));
    fs::rename(root / "pack", elsewhere.path / "pack");
    require(expect(inside, "a file in a directory which was moved away"), "a file which is gone was not structural");
    fs::rename(elsewhere.path / "other", root / "pack");
    require(expect(inside, "an equal-looking file in a directory which was swapped"), "a swapped file was not structural");
    // A folder which has been there from the start, and has files only further down.
    fs::rename(root / "old", elsewhere.path / "old");
    require(expect(root / "old" / "icons" / "cube.png", "a file in an old directory which was moved away"), "a file of an old directory was not structural");
}

/** Make a directory look like one which OneDrive synchronizes, or like a link. */
bool setReparsePoint(fs::path const& directory, DWORD tag) {
    auto const handle = CreateFileW(directory.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    // Tags of other vendors than Microsoft carry a GUID.
    REPARSE_GUID_DATA_BUFFER data{};
    data.ReparseTag = tag;
    data.ReparseGuid = {0x4d2f5c1a, 0x7a30, 0x4a5e, {0x9b, 0x11, 0x3c, 0x55, 0x20, 0x8e, 0x61, 0x7f}};
    DWORD bytes = 0;
    auto const done = DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, &data, REPARSE_GUID_DATA_BUFFER_HEADER_SIZE,
        nullptr, 0, &bytes, nullptr);
    CloseHandle(handle);
    return done;
}

void testWatcherInSynchronizedFolders() {
    TemporaryDirectory directory;
    fs::create_directories(directory.path / "cloud");
    auto const old = directory.path / "cloud" / "old.png";
    write(old, "x");
    // Bit 28 marks a tag which can be set on a directory with files in it.
    if (!setReparsePoint(directory.path / "cloud", 0x10000123)) return;
    // Following this link would never end.
    std::system(("mklink /J \"" + (directory.path / "loop").string() + "\" \"" + directory.path.string() + "\" >nul").c_str());
    require(fs::exists(directory.path / "loop" / "cloud"), "cannot create a link");
    DirectoryWatcher watcher(directory.path, 20ms);
    watcher.waitUntilReady();
    write(old, "yy");
    auto const known = collect(watcher, [&](auto const& found) { return eventFor(found, old); });
    require(eventFor(known, old) && !eventFor(known, old)->structural, "a synchronized folder was not searched at the start");
    write(directory.path / "cloud" / "a.png", "x");
    auto const events = collect(watcher, [&](auto const& found) { return eventFor(found, directory.path / "cloud" / "a.png"); });
    require(eventFor(events, directory.path / "cloud" / "a.png"), "a file in a synchronized folder was missed");
    // A rescan which overlooks the folder would report its files as gone or new.
    // It can have found the new file before Windows' own report of it came.
    auto const later = collect(watcher, [](auto&) { return false; }, 200ms);
    require(std::ranges::none_of(later, [&](auto const& event) { return event.structural && event.key != fileKey(directory.path / "cloud" / "a.png"); }),
        "files were found again");
    // A new folder is searched at once, together with everything else.
    auto const added = directory.path / "added" / "b.png";
    fs::create_directories(added.parent_path());
    write(added, "x");
    auto const search = collect(watcher, [&](auto const& found) { return eventFor(found, added); });
    require(eventFor(search, added), "a file in a new folder was missed");
    for (auto const* found : {&known, &events, &later, &search}) {
        require(std::ranges::none_of(*found, [](auto const& event) { return event.key.contains(L"\\loop\\"); }),
            "files were found through a link");
    }
    write(directory.path / "cloud" / "a.png", "yy");
    auto const edit = collect(watcher, [&](auto const& found) { return eventFor(found, directory.path / "cloud" / "a.png"); });
    require(eventFor(edit, directory.path / "cloud" / "a.png") && !eventFor(edit, directory.path / "cloud" / "a.png")->structural,
        "an edit in a synchronized folder was taken for a new file");
}

void testWatcherOverflow() {
    TemporaryDirectory directory;
    auto const root = directory.path;
    fs::create_directories(root / "cloud");
    setReparsePoint(root / "cloud", 0x10000123);
    // Following this link would never end.
    std::system(("mklink /J \"" + (root / "loop").string() + "\" \"" + root.string() + "\" >nul").c_str());
    require(fs::exists(root / "loop" / "cloud"), "cannot create a link");
    DirectoryWatcher watcher(root, 1h);
    watcher.waitUntilReady();
    // Far more than fits into the notification buffer.
    constexpr unsigned kFiles = 4000;
    auto const prefix = std::string(60, 'n');
    auto const all = [&](char const* what, bool gone, auto&& action) {
        std::vector<std::thread> threads;
        for (unsigned thread = 0; thread < 8; ++thread) threads.emplace_back([&, thread] {
            for (auto i = thread; i < kFiles; i += 8) action((i / 8 % 2 ? root / "cloud" : root) / (prefix + std::to_string(i)));
        });
        for (auto& thread : threads) thread.join();
        std::set<FileKey> seen;
        bool others = false;
        for (auto const deadline = Clock::now() + 5s; seen.size() < kFiles && Clock::now() < deadline;) {
            for (auto const& event : watcher.takeChanges()) {
                others = others || !event.key.ends_with(L".png") || event.key.contains(L"\\loop\\");
                if (!gone || !fs::exists(event.path)) seen.insert(event.key);
            }
            std::this_thread::sleep_for(1ms);
        }
        require(seen.size() == kFiles, "only " + std::to_string(seen.size()) + " of " + std::to_string(kFiles) + " files were reported as " + what);
        require(!others, "other files were reported, or files were found through a link");
    };
    all("new", false, [](fs::path path) { write(path += ".txt", "x"); write(path.replace_extension(".png"), "x"); });
    all("deleted", true, [](fs::path path) { fs::remove(path += ".png"); });
}

void testWatcherRescanAndShutdown() {
    TemporaryDirectory directory;
    auto start = Clock::now();
    {
        DirectoryWatcher watcher(directory.path / "missing", 20ms);
        watcher.waitUntilReady();
    }
    { DirectoryWatcher watcher(directory.path, 1h); }
    require(Clock::now() - start < 1s, "shutting down is slow");

    // The folder can also appear later.
    auto const late = directory.path / "late";
    DirectoryWatcher watcher(late, 1h);
    watcher.waitUntilReady();
    fs::create_directories(late);
    write(late / "a.png", "x");
    auto const events = collect(watcher, [&](auto const& found) { return eventFor(found, late / "a.png"); });
    require(eventFor(events, late / "a.png"), "a folder which was created later is not watched");
}

void testFileVersions() {
    TemporaryDirectory directory;
    auto const path = directory.path / "a.png";
    std::string bytes;
    FileVersion before, after;
    require(readFile(path, bytes, before) == ReadStatus::Missing && readFile(directory.path / "none" / "a.png", bytes, before) == ReadStatus::Missing
        && !readVersion(path, before), "a missing file");
    write(path, "");
    require(readFile(path, bytes, before) == ReadStatus::Busy, "an empty file is not finished yet");
    require(readFile(directory.path, bytes, before) == ReadStatus::Busy, "a folder is not a file");
    write(path, "first");
    require(readFile(path, bytes, before) == ReadStatus::Ok && bytes == "first" && readVersion(path, after) && before == after, "reading");
    // Some programs copy the time of the original.
    auto const time = fs::last_write_time(path);
    std::this_thread::sleep_for(30ms);
    write(path, "again");
    fs::last_write_time(path, time);
    require(readVersion(path, after) && after != before && after.writeTime == before.writeTime, "a save with a restored time was not noticed");
}

void testReadingDoesNotBlockWriters() {
    TemporaryDirectory directory;
    auto const path = directory.path / "busy.png";
    write(path, std::string(1 << 20, 'a'));
    std::atomic_bool stop = false;
    std::atomic<unsigned> complete = 0;
    std::thread reader([&] {
        std::string bytes;
        FileVersion version;
        while (!stop) if (readFile(path, bytes, version) == ReadStatus::Ok) {
            // A torn read would mix two versions.
            if (std::ranges::all_of(bytes, [&](char c) { return c == bytes[0]; })) ++complete;
            else { complete = 0; stop = true; }
        }
    });
    unsigned failures = 0;
    for (unsigned i = 0; i < 150; ++i) {
        std::string const text(1 << 20, static_cast<char>('a' + i % 26));
        if (i % 2) {
            // Windows never replaces a file while anything has it open, so
            // this can need another try no matter how the reader shares it.
            auto const temporary = directory.path / "next.tmp";
            write(temporary, text);
            while (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) std::this_thread::yield();
            continue;
        }
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        failures += !output.write(text.data(), static_cast<std::streamsize>(text.size()));
    }
    std::this_thread::sleep_for(20ms);
    auto const torn = stop.exchange(true);
    reader.join();
    require(!torn, "a mixture of two versions was read");
    require(!failures, std::to_string(failures) + " saves failed because the file was being read");
    require(complete > 0, "the file was never read");
}

/** Sleeping is far less precise than this. */
void spin(std::chrono::microseconds duration) {
    for (auto const end = Clock::now() + duration; Clock::now() < end;) std::this_thread::yield();
}

ReloadResult waitFor(ReloadWorker& worker) {
    for (auto const deadline = Clock::now() + 5s; Clock::now() < deadline; std::this_thread::sleep_for(1ms))
        if (worker.hasResult()) if (auto result = worker.takeResult()) return std::move(*result);
    throw std::runtime_error("the worker did not finish");
}

void testWorker() {
    TemporaryDirectory directory;
    auto const image = directory.path / "sheet.png", atlas = directory.path / "sheet.plist";
    auto pixels = pattern(512, 512);
    write(image, png(pixels, 512, 512));
    auto const text = plist(frame3("a", 0, 0, 8, 8) + frame3("b", 8, 0, 8, 8));
    write(atlas, text);

    ReloadWorker worker;
    ReloadJob job;
    job.id = 1;
    job.image = ImageRequest{image, false, 4096, 512, 512, nullptr};
    job.atlases.push_back({atlas, fileKey(atlas), nullptr, true});
    std::vector<unsigned char> staging(512 * 512 * 4 + 16, 0xCD);
    job.staging = std::span(staging).first(512 * 512 * 4);
    worker.submit(job);
    auto result = waitFor(worker);
    require(result.id == 1 && result.image && result.image->status == LoadStatus::Ok && result.atlases.size() == 1, "result");
    require(result.image->areas == std::vector<PixelRect>{{0, 0, 512, 512}} && result.image->staged
        && !std::memcmp(staging.data(), pixels.data(), pixels.size()), "the first version is not staged completely");
    require(std::ranges::all_of(std::span(staging).last(16), [](auto byte) { return byte == 0xCD; }), "staging memory was overrun");
    auto const grid = result.image->image->grid;
    auto const document = result.atlases[0].document;
    require(result.atlases[0].status == LoadStatus::Ok && document && document->frames().size() == 2, "atlas");
    result = {};

    // The next version only reports what is different.
    pixels[0] ^= 255;
    write(image, png(pixels, 512, 512));
    write(atlas, plist(frame3("a", 0, 0, 8, 8) + frame3("b", 9, 0, 8, 8)));
    job.id = 2;
    job.image->applied = grid;
    job.atlases[0].applied = document;
    worker.submit(job);
    result = waitFor(worker);
    require(result.image->areas == std::vector<PixelRect>{{0, 0, 64, 64}} && result.image->staged, "changed area");
    for (unsigned y = 0; y < 64; ++y)
        require(!std::memcmp(&staging[y * 64 * 4], &pixels[y * 512 * 4], 64 * 4), "the changed area is staged wrongly");
    require(result.atlases[0].changes.changed.size() == 1 && result.atlases[0].previous == document, "changed frames");

    // Staging can also be done afterwards, from the same decoded image.
    std::ranges::fill(staging, static_cast<unsigned char>(0));
    worker.stage(3, result.image->image, {{0, 0, 512, 512}}, std::span(staging));
    result = waitFor(worker);
    require(result.id == 3 && result.image->staged && !std::memcmp(staging.data(), pixels.data(), pixels.size()), "separate staging");

    // Atlases of an image are only loaded when its size changed.
    job.id = 4;
    job.atlases[0].edited = false;
    job.atlases[0].applied = nullptr;
    worker.submit(job);
    require(waitFor(worker).atlases.empty(), "an unrelated atlas was loaded");
    job.id = 5;
    job.image->currentWidth = 256;
    worker.submit(job);
    result = waitFor(worker);
    require(result.atlases.size() == 1 && result.image->areas.size() == 1 && result.image->areas[0].width == 512, "resized image");

    write(image, png(pixels, 512, 512).substr(0, 9000));
    write(atlas, text.substr(0, 200));
    job.id = 6;
    job.atlases[0].edited = true;
    worker.submit(job);
    result = waitFor(worker);
    require(result.image->status == LoadStatus::Retry && result.atlases[0].status == LoadStatus::Retry, "half-written files must be retried");
    fs::remove(image);
    write(atlas, plist("", 9));
    job.id = 7;
    worker.submit(job);
    result = waitFor(worker);
    require(result.image->status == LoadStatus::Missing && result.atlases[0].status == LoadStatus::Invalid, "missing and invalid files");
}

/** Overwrite a file in place such that nothing but its contents changes. */
void writeUnnoticeably(fs::path const& path, std::string_view text) {
    auto const file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    FILE_BASIC_INFO times{};
    DWORD written = 0;
    auto const done = GetFileInformationByHandleEx(file, FileBasicInfo, &times, sizeof(times))
        && WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr)
        && SetFileInformationByHandle(file, FileBasicInfo, &times, sizeof(times));
    CloseHandle(file);
    require(done, "cannot overwrite " + path.string());
}

void testWorkerWithEqualFileTimes() {
    // Two saves can fall within one step of the clock that dates files, which
    // is two seconds on some drives. The later one must still win.
    TemporaryDirectory directory;
    auto const image = directory.path / "sheet.png";
    auto const first = pattern(32, 32, 1), second = pattern(32, 32, 2);
    write(image, png(first, 32, 32));
    FileVersion before, after;
    ReloadWorker worker;
    ReloadJob job;
    job.id = 1;
    job.image = ImageRequest{image, false, 4096, 32, 32, nullptr, 1};
    worker.submit(job);
    require(!std::memcmp(waitFor(worker).image->image->pixels.get(), first.data(), first.size()), "the first version");
    require(readVersion(image, before), "version");
    writeUnnoticeably(image, png(second, 32, 32));
    require(readVersion(image, after) && before == after, "the two versions can be told apart");
    job.id = 2;
    job.image->save = 2;
    worker.submit(job);
    require(!std::memcmp(waitFor(worker).image->image->pixels.get(), second.data(), second.size()),
        "a save was ignored because the file's times did not change");
}

void testWorkerCancellation() {
    TemporaryDirectory directory;
    auto const image = directory.path / "sheet.png";
    auto const pixels = pattern(512, 512);
    write(image, png(pixels, 512, 512));
    ReloadWorker worker;
    std::mt19937 random(11);
    Pixels staging(pixels.size());
    for (std::uint64_t id = 1; id <= 200; ++id) {
        ReloadJob job;
        job.id = id;
        job.image = ImageRequest{image, false, 4096, 512, 512, nullptr};
        job.staging = staging;
        worker.submit(job);
        spin(std::chrono::microseconds(random() % 6'000));
        worker.cancel();
        // From here on the memory belongs to the game again.
        std::ranges::fill(staging, static_cast<unsigned char>(id));
        spin(500us);
        require(std::ranges::all_of(staging, [&](auto byte) { return byte == static_cast<unsigned char>(id); }),
            "the worker wrote to staging memory after it was cancelled");
        require(!worker.hasResult(), "a cancelled job published a result");
    }
    ReloadJob first, second;
    first.id = 100;
    first.image = ImageRequest{image, false, 4096, 512, 512, nullptr};
    second = first;
    second.id = 101;
    second.image->premultiplied = true;
    worker.submit(first);
    worker.submit(second);
    auto const result = waitFor(worker);
    require(result.id == 101 && result.image->image->premultiplied, "a replaced job published its result");
}

} // namespace

int main() {
    std::pair<char const*, void(*)()> const tests[] = {
        {"pointer map", testPointerMap},
        {"file keys", testFileKeys},
        {"atlas formats", testAtlasFormats},
        {"incomplete and invalid atlases", testAtlasProblems},
        {"unusual XML", testUnusualXml},
        {"unusual atlases", testUnusualAtlases},
        {"atlas comparison", testAtlasChanges},
        {"image decoding", testDecoding},
        {"PNG filters", testPngFilters},
        {"images without AVX2", testOlderComputers},
        {"released memory", testReleasedMemory},
        {"changed image areas", testChangedAreas},
        {"directory watcher", testWatcher},
        {"directory watcher in synchronized folders", testWatcherInSynchronizedFolders},
        {"directory watcher overflow", testWatcherOverflow},
        {"directory watcher shutdown", testWatcherRescanAndShutdown},
        {"file versions", testFileVersions},
        {"reading while saving", testReadingDoesNotBlockWriters},
        {"reload worker", testWorker},
        {"reload worker with equal file times", testWorkerWithEqualFileTimes},
        {"reload worker cancellation", testWorkerCancellation},
    };
    int failed = 0;
    for (auto const& [name, test] : tests) {
        auto const start = Clock::now();
        try {
            test();
            std::printf("PASS: %s (%lld ms)\n", name, std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
        } catch (std::exception const& error) {
            std::printf("FAIL: %s: %s\n", name, error.what());
            ++failed;
        }
    }
    return failed != 0;
}
