#include "AtlasInventory.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#ifndef interface
// Some Geode translation units undefine the Windows COM `interface` helper
// after their PCH has been built. xmllite.h still uses it for its C++ forward
// declarations, so restore the SDK spelling only for this include.
#define ATR_XML_INTERFACE_RESTORED
#define interface struct
#endif
#include <xmllite.h>
#ifdef ATR_XML_INTERFACE_RESTORED
#undef interface
#undef ATR_XML_INTERFACE_RESTORED
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cerrno>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>
#include <string_view>
#include <utility>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "xmllite.lib")

namespace {

using Path = std::filesystem::path;

constexpr std::uint64_t kMaxSnapshotBytes = 256ull * 1024ull * 1024ull;

struct Handle {
    HANDLE value = INVALID_HANDLE_VALUE;

    ~Handle() {
        if (value != INVALID_HANDLE_VALUE) CloseHandle(value);
    }

    Handle() = default;
    explicit Handle(HANDLE value_) : value(value_) {}
    Handle(Handle const&) = delete;
    Handle& operator=(Handle const&) = delete;
    Handle(Handle&& other) noexcept : value(other.value) {
        other.value = INVALID_HANDLE_VALUE;
    }
    Handle& operator=(Handle&& other) noexcept {
        if (this == &other) return *this;
        if (value != INVALID_HANDLE_VALUE) CloseHandle(value);
        value = other.value;
        other.value = INVALID_HANDLE_VALUE;
        return *this;
    }
};

struct Stream {
    IStream* value = nullptr;

    ~Stream() {
        if (value) value->Release();
    }

    Stream() = default;
    Stream(Stream const&) = delete;
    Stream& operator=(Stream const&) = delete;
};

struct Reader {
    IXmlReader* value = nullptr;

    ~Reader() {
        if (value) value->Release();
    }

    Reader() = default;
    Reader(Reader const&) = delete;
    Reader& operator=(Reader const&) = delete;
};

struct ComApartment {
    HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    ~ComApartment() {
        if (SUCCEEDED(result)) CoUninitialize();
    }

    bool usable() const {
        // RPC_E_CHANGED_MODE means the caller already initialized COM on this
        // thread with a different apartment model; COM is still usable.
        return SUCCEEDED(result) || result == RPC_E_CHANGED_MODE;
    }
};

struct Node {
    std::string name;
    std::string text;
    std::vector<std::unique_ptr<Node>> children;
};

struct Snapshot {
    Handle handle;
    std::vector<unsigned char> bytes;
    atr::FileVersion version{};
};

atr::InventoryDocument result(atr::InventoryStatus status, std::string message = {}) {
    atr::InventoryDocument document;
    document.status = status;
    document.message = std::move(message);
    return document;
}

std::string wideToUtf8(WCHAR const* text, UINT length) {
    if (!text || !length) return {};
    auto const size = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, text, static_cast<int>(length),
        nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string converted(static_cast<std::size_t>(size), '\0');
    if (WideCharToMultiByte(
            CP_UTF8, WC_ERR_INVALID_CHARS, text, static_cast<int>(length),
            converted.data(), size, nullptr, nullptr) != size) {
        return {};
    }
    return converted;
}

std::string filenameUtf8(Path const& path) {
    auto wide = path.filename().wstring();
    if (wide.empty() || wide.size() > std::numeric_limits<UINT>::max()) return {};
    return wideToUtf8(wide.c_str(), static_cast<UINT>(wide.size()));
}

bool captureVersion(HANDLE handle, atr::FileVersion& version) {
    if (handle == INVALID_HANDLE_VALUE) return false;

    BY_HANDLE_FILE_INFORMATION information{};
    FILE_BASIC_INFO basic{};
    if (!GetFileInformationByHandle(handle, &information)
        || !GetFileInformationByHandleEx(
            handle, FileBasicInfo, &basic, sizeof(basic))) {
        return false;
    }
    if ((information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return false;
    }

    auto const index = (static_cast<std::uint64_t>(information.nFileIndexHigh) << 32)
        | information.nFileIndexLow;
    version = atr::FileVersion{
        true,
        index,
        (static_cast<std::uint64_t>(information.nFileSizeHigh) << 32)
            | information.nFileSizeLow,
        basic.LastWriteTime.QuadPart,
        basic.ChangeTime.QuadPart,
    };
    return true;
}

std::optional<Snapshot> readSnapshot(Path const& path) {
    Handle handle(CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (handle.value == INVALID_HANDLE_VALUE) return std::nullopt;

    LARGE_INTEGER size{};
    if (!GetFileSizeEx(handle.value, &size) || size.QuadPart <= 0
        || static_cast<std::uint64_t>(size.QuadPart) > kMaxSnapshotBytes
        || static_cast<std::uint64_t>(size.QuadPart) > std::numeric_limits<DWORD>::max()) {
        return std::nullopt;
    }

    Snapshot snapshot;
    snapshot.handle = std::move(handle);
    snapshot.bytes.resize(static_cast<std::size_t>(size.QuadPart));
    if (!captureVersion(snapshot.handle.value, snapshot.version)) return std::nullopt;

    DWORD read = 0;
    if (!ReadFile(
            snapshot.handle.value, snapshot.bytes.data(),
            static_cast<DWORD>(snapshot.bytes.size()), &read, nullptr)
        || read != snapshot.bytes.size()) {
        return std::nullopt;
    }

    atr::FileVersion after{};
    if (!captureVersion(snapshot.handle.value, after) || after != snapshot.version) {
        return std::nullopt;
    }
    // The handle is only needed to make the byte read itself a consistent
    // snapshot. Close it before parsing so the final public version check can
    // open the path with normal read/write/delete sharing.
    snapshot.handle = Handle{};
    return snapshot;
}

bool whitespaceOnly(std::string_view text) {
    return std::all_of(text.begin(), text.end(), [](unsigned char character) {
        return character == ' ' || character == '\t' || character == '\r'
            || character == '\n';
    });
}

bool appendXmlText(Node& node, WCHAR const* value, UINT length) {
    if (!value || !length) return true;
    auto text = wideToUtf8(value, length);
    if (text.empty() && length != 0) return false;
    node.text += text;
    return true;
}

bool parseXml(std::vector<unsigned char> const& bytes, std::unique_ptr<Node>& root) {
    ComApartment com;
    if (!com.usable()) return false;

    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes.size());
    if (!memory) return false;

    auto* destination = GlobalLock(memory);
    if (!destination) {
        GlobalFree(memory);
        return false;
    }
    std::copy(bytes.begin(), bytes.end(), static_cast<unsigned char*>(destination));
    GlobalUnlock(memory);

    Stream stream;
    auto streamResult = CreateStreamOnHGlobal(memory, TRUE, &stream.value);
    if (FAILED(streamResult)) {
        GlobalFree(memory);
        return false;
    }

    Reader reader;
    auto readerResult = CreateXmlReader(
        __uuidof(IXmlReader), reinterpret_cast<void**>(&reader.value), nullptr);
    if (FAILED(readerResult)) return false;

    if (FAILED(reader.value->SetProperty(XmlReaderProperty_XmlResolver, 0))
        || FAILED(reader.value->SetProperty(
            XmlReaderProperty_DtdProcessing, DtdProcessing_Parse))
        || FAILED(reader.value->SetProperty(XmlReaderProperty_MaxElementDepth, 128))
        || FAILED(reader.value->SetProperty(XmlReaderProperty_MaxEntityExpansion, 4096))
        || FAILED(reader.value->SetInput(stream.value))) {
        return false;
    }

    std::vector<Node*> stack;
    for (;;) {
        XmlNodeType type{};
        auto next = reader.value->Read(&type);
        if (next == S_FALSE) break;
        if (FAILED(next)) return false;

        switch (type) {
        case XmlNodeType_Element: {
            const WCHAR* name = nullptr;
            UINT length = 0;
            if (FAILED(reader.value->GetQualifiedName(&name, &length))
                || !name || !length) {
                return false;
            }

            auto node = std::make_unique<Node>();
            node->name = wideToUtf8(name, length);
            if (node->name.empty()) return false;
            auto* raw = node.get();
            if (stack.empty()) {
                if (root) return false;
                root = std::move(node);
            } else {
                stack.back()->children.push_back(std::move(node));
            }

            auto const empty = reader.value->IsEmptyElement();
            if (!empty) stack.push_back(raw);
            break;
        }
        case XmlNodeType_EndElement:
            if (stack.empty()) return false;
            stack.pop_back();
            break;
        case XmlNodeType_Text:
        case XmlNodeType_CDATA:
        case XmlNodeType_Whitespace: {
            if (stack.empty()) {
                const WCHAR* value = nullptr;
                UINT length = 0;
                if (FAILED(reader.value->GetValue(&value, &length))) return false;
                auto text = wideToUtf8(value, length);
                if (!whitespaceOnly(text)) return false;
                break;
            }
            const WCHAR* value = nullptr;
            UINT length = 0;
            if (FAILED(reader.value->GetValue(&value, &length))
                || !appendXmlText(*stack.back(), value, length)) {
                return false;
            }
            break;
        }
        case XmlNodeType_Comment:
        case XmlNodeType_ProcessingInstruction:
        case XmlNodeType_XmlDeclaration:
            break;
        case XmlNodeType_DocumentType:
            // Standard Apple plist files carry a public DOCTYPE. XmlLite may
            // report it as a token after parsing; the inventory only needs the
            // element tree and never resolves external entities.
            break;
        default:
            // XmlLite exposes entity replacement text through the normal text
            // token stream. Any node type outside the plist tree is rejected
            // so the worker cannot silently accept a second document shape.
            return false;
        }
    }
    return root && stack.empty();
}

bool isElement(Node const& node, std::string_view name) {
    return node.name == name;
}

using Dictionary = std::vector<std::pair<std::string_view, Node const*>>;

bool readDictionary(Node const& node, Dictionary& values) {
    if (!isElement(node, "dict") || node.children.size() % 2 != 0) return false;

    for (std::size_t index = 0; index < node.children.size(); index += 2) {
        auto const& key = *node.children[index];
        auto const& value = *node.children[index + 1];
        if (!isElement(key, "key") || !key.children.empty() || key.text.empty()
            || isElement(value, "key")) {
            return false;
        }
        auto const keyText = std::string_view(key.text);
        if (std::any_of(values.begin(), values.end(), [&](auto const& pair) {
                return pair.first == keyText;
            })) {
            return false;
        }
        values.emplace_back(keyText, &value);
    }
    return true;
}

Node const* dictionaryValue(Dictionary const& dictionary, std::string_view key) {
    auto found = std::find_if(dictionary.begin(), dictionary.end(),
        [&](auto const& value) { return value.first == key; });
    return found == dictionary.end() ? nullptr : found->second;
}

std::string trim(std::string_view text) {
    auto begin = text.begin();
    auto end = text.end();
    while (begin != end && std::isspace(static_cast<unsigned char>(*begin))) ++begin;
    while (end != begin && std::isspace(static_cast<unsigned char>(*(end - 1)))) --end;
    return std::string(begin, end);
}

bool numeric(Node const& node, double& value) {
    if (!isElement(node, "integer") && !isElement(node, "real")
        && !isElement(node, "string")) return false;
    if (!node.children.empty()) return false;
    auto text = trim(node.text);
    if (text.empty()) return false;
    char* end = nullptr;
    errno = 0;
    auto parsed = std::strtod(text.c_str(), &end);
    if (errno == ERANGE || end == text.c_str() || !std::isfinite(parsed)) return false;
    while (*end && std::isspace(static_cast<unsigned char>(*end))) ++end;
    if (*end != '\0') return false;
    value = parsed;
    return true;
}

bool integer(Node const& node, int& value) {
    double parsed = 0;
    if (!numeric(node, parsed) || parsed < std::numeric_limits<int>::min()
        || parsed > std::numeric_limits<int>::max()
        || std::floor(parsed) != parsed) return false;
    value = static_cast<int>(parsed);
    return true;
}

class NumberReader {
public:
    explicit NumberReader(std::string_view text) : m_text(text) {}

    bool punctuation(char expected) {
        skipWhitespace();
        if (m_position >= m_text.size() || m_text[m_position] != expected) return false;
        ++m_position;
        return true;
    }

    bool number(double& value) {
        skipWhitespace();
        if (m_position >= m_text.size()) return false;
        auto remaining = std::string(m_text.substr(m_position));
        char* end = nullptr;
        errno = 0;
        auto parsed = std::strtod(remaining.c_str(), &end);
        if (errno == ERANGE || end == remaining.c_str() || !std::isfinite(parsed)) return false;
        auto consumed = static_cast<std::size_t>(end - remaining.c_str());
        m_position += consumed;
        value = parsed;
        return true;
    }

    bool done() {
        skipWhitespace();
        return m_position == m_text.size();
    }

private:
    void skipWhitespace() {
        while (m_position < m_text.size()
            && std::isspace(static_cast<unsigned char>(m_text[m_position]))) {
            ++m_position;
        }
    }

    std::string_view m_text;
    std::size_t m_position = 0;
};

bool parsePoint(std::string_view text) {
    NumberReader reader(text);
    double x = 0;
    double y = 0;
    return reader.punctuation('{') && reader.number(x) && reader.punctuation(',')
        && reader.number(y) && reader.punctuation('}') && reader.done();
}

bool parseSize(std::string_view text, bool requirePositive = true) {
    NumberReader reader(text);
    double width = 0;
    double height = 0;
    if (!reader.punctuation('{') || !reader.number(width)
        || !reader.punctuation(',') || !reader.number(height)
        || !reader.punctuation('}') || !reader.done()) return false;
    return !requirePositive || (width > 0 && height > 0);
}

bool parseRect(std::string_view text) {
    NumberReader reader(text);
    double x = 0;
    double y = 0;
    double width = 0;
    double height = 0;
    if (!reader.punctuation('{') || !reader.punctuation('{') || !reader.number(x)
        || !reader.punctuation(',') || !reader.number(y) || !reader.punctuation('}')
        || !reader.punctuation(',') || !reader.punctuation('{') || !reader.number(width)
        || !reader.punctuation(',') || !reader.number(height)
        || !reader.punctuation('}') || !reader.punctuation('}') || !reader.done()) {
        return false;
    }
    return x >= 0 && y >= 0 && width > 0 && height > 0;
}

bool boolean(Node const& node) {
    if (isElement(node, "true") || isElement(node, "false")) {
        return node.text.empty() && node.children.empty();
    }
    if (!isElement(node, "string")) return false;
    if (!node.children.empty()) return false;
    auto text = trim(node.text);
    return text == "true" || text == "false" || text == "1" || text == "0";
}

bool stringValue(Node const& node, std::string& value) {
    if (!isElement(node, "string")) return false;
    if (!node.children.empty()) return false;
    value = node.text;
    return true;
}

enum class Shape : std::uint8_t {
    Point,
    Size,
    Rect,
};

bool geometry(Dictionary const& frame, int format, std::string& error) {
    auto requireNumber = [&](std::string_view key) {
        auto* value = dictionaryValue(frame, key);
        double ignored = 0;
        return value && numeric(*value, ignored);
    };
    auto requireString = [&](std::string_view key, Shape shape) {
        auto* value = dictionaryValue(frame, key);
        if (!value) return false;
        std::string text;
        if (!stringValue(*value, text)) return false;
        if (shape == Shape::Point) return parsePoint(text);
        if (shape == Shape::Rect) return parseRect(text);
        return parseSize(text);
    };

    if (format == 0) {
        for (auto key : {"x", "y", "width", "height", "offsetX", "offsetY"}) {
            if (!requireNumber(key)) {
                error = "format 0 frame is missing numeric geometry";
                return false;
            }
        }
        for (auto key : {"originalWidth", "originalHeight"}) {
            if (auto* value = dictionaryValue(frame, key)) {
                double ignored = 0;
                if (!numeric(*value, ignored)) {
                    error = "format 0 frame has invalid original dimensions";
                    return false;
                }
            }
        }
        return true;
    }
    if (format == 1 || format == 2) {
        if (!requireString("frame", Shape::Rect)
            || !requireString("offset", Shape::Point)
            || !requireString("sourceSize", Shape::Size)) {
            error = "atlas frame has invalid frame/offset/sourceSize";
            return false;
        }
        if (format == 2) {
            if (auto* rotated = dictionaryValue(frame, "rotated"); rotated && !boolean(*rotated)) {
                error = "format 2 frame has invalid rotated value";
                return false;
            }
        }
        return true;
    }

    if (!requireString("spriteSize", Shape::Size)
        || !requireString("spriteOffset", Shape::Point)
        || !requireString("spriteSourceSize", Shape::Size)
        || !requireString("textureRect", Shape::Rect)) {
        error = "format 3 frame has invalid geometry";
        return false;
    }
    if (auto* rotated = dictionaryValue(frame, "textureRotated"); rotated && !boolean(*rotated)) {
        error = "format 3 frame has invalid textureRotated value";
        return false;
    }
    return true;
}

bool aliasesFor(
    Dictionary const& frame,
    std::string_view canonical,
    std::vector<std::pair<std::string, std::string>>& output,
    std::string& error
) {
    auto* aliasesNode = dictionaryValue(frame, "aliases");
    if (!aliasesNode) return true;
    if (!isElement(*aliasesNode, "array")) {
        error = "atlas aliases value is not an array";
        return false;
    }
    for (auto const& child : aliasesNode->children) {
        std::string alias;
        if (!stringValue(*child, alias) || alias.empty()) {
            error = "atlas alias is not a non-empty string";
            return false;
        }
        if (std::any_of(output.begin(), output.end(), [&](auto const& pair) {
                return pair.first == alias;
            })) {
            error = "atlas alias is declared more than once";
            return false;
        }
        output.emplace_back(std::move(alias), std::string(canonical));
    }
    return true;
}

atr::InventoryDocument parseInventory(Path const& path, Snapshot const& snapshot) {
    constexpr std::string_view binaryMagic = "bplist00";
    if (snapshot.bytes.size() >= binaryMagic.size()
        && std::equal(binaryMagic.begin(), binaryMagic.end(), snapshot.bytes.begin())) {
        auto document = result(atr::InventoryStatus::Unsupported,
            "binary property lists are unsupported by the XML inventory reader");
        document.version = snapshot.version;
        return document;
    }

    std::unique_ptr<Node> root;
    if (!parseXml(snapshot.bytes, root)) {
        auto document = result(atr::InventoryStatus::Retry,
            "property list XML is incomplete or malformed");
        document.version = snapshot.version;
        return document;
    }
    if (!isElement(*root, "plist") || root->children.size() != 1
        || !isElement(*root->children.front(), "dict")) {
        auto document = result(atr::InventoryStatus::Unsupported,
            "property list root is not a dictionary");
        document.version = snapshot.version;
        return document;
    }

    Dictionary plist;
    if (!readDictionary(*root->children.front(), plist)) {
        auto document = result(atr::InventoryStatus::Unsupported,
            "property list dictionary is malformed");
        document.version = snapshot.version;
        return document;
    }

    auto* framesNode = dictionaryValue(plist, "frames");
    if (!framesNode) {
        auto document = result(atr::InventoryStatus::NotAtlas,
            "property list has no frames dictionary");
        document.version = snapshot.version;
        return document;
    }
    Dictionary frames;
    if (!readDictionary(*framesNode, frames)) {
        auto document = result(atr::InventoryStatus::Unsupported,
            "atlas frames value is not a dictionary");
        document.version = snapshot.version;
        return document;
    }

    int format = 0;
    if (auto* metadataNode = dictionaryValue(plist, "metadata")) {
        Dictionary metadata;
        if (!readDictionary(*metadataNode, metadata)) {
            auto document = result(atr::InventoryStatus::Unsupported,
                "atlas metadata value is not a dictionary");
            document.version = snapshot.version;
            return document;
        }
        if (auto* formatNode = dictionaryValue(metadata, "format"); formatNode
            && !integer(*formatNode, format)) {
            auto document = result(atr::InventoryStatus::Unsupported,
                "atlas metadata format is not an integer");
            document.version = snapshot.version;
            return document;
        }
        if (format < 0 || format > 3) {
            auto document = result(atr::InventoryStatus::Unsupported,
                "atlas metadata format is outside the supported 0-3 range");
            document.version = snapshot.version;
            return document;
        }
    }

    atr::InventoryDocument document;
    document.version = snapshot.version;
    document.format = format;

    if (auto* metadataNode = dictionaryValue(plist, "metadata")) {
        Dictionary metadata;
        if (!readDictionary(*metadataNode, metadata)) {
            document.status = atr::InventoryStatus::Unsupported;
            document.message = "atlas metadata value is not a dictionary";
            return document;
        }
        if (auto* texture = dictionaryValue(metadata, "textureFileName")) {
            if (!stringValue(*texture, document.textureFileName)) {
                document.status = atr::InventoryStatus::Unsupported;
                document.message = "atlas textureFileName is not a string";
                return document;
            }
        }
        if (document.textureFileName.empty()) {
            if (auto* realTexture = dictionaryValue(metadata, "realTextureFileName")) {
                if (!stringValue(*realTexture, document.textureFileName)) {
                    document.status = atr::InventoryStatus::Unsupported;
                    document.message = "atlas realTextureFileName is not a string";
                    return document;
                }
            }
        }
    }
    if (document.textureFileName.empty()) {
        auto fallback = path.filename();
        fallback.replace_extension(L".png");
        document.textureFileName = filenameUtf8(fallback);
        if (document.textureFileName.empty()) {
            document.status = atr::InventoryStatus::Unsupported;
            document.message = "atlas texture filename could not be converted to UTF-8";
            return document;
        }
    }

    std::string geometryError;
    for (auto const& [name, value] : frames) {
        if (name.empty() || !value || !isElement(*value, "dict")) {
            document.status = atr::InventoryStatus::Unsupported;
            document.message = "atlas frame name or dictionary is invalid";
            return document;
        }
        Dictionary frame;
        if (!readDictionary(*value, frame)
            || !geometry(frame, format, geometryError)
            || !aliasesFor(frame, name, document.aliases, geometryError)) {
            document.status = atr::InventoryStatus::Unsupported;
            document.message = geometryError.empty()
                ? "atlas frame dictionary is malformed" : geometryError;
            return document;
        }
        document.frames.emplace_back(name);
    }
    for (auto const& [alias, target] : document.aliases) {
        if (std::find(document.frames.begin(), document.frames.end(), alias)
                != document.frames.end()
            || std::find(document.frames.begin(), document.frames.end(), target)
                == document.frames.end()) {
            document.status = atr::InventoryStatus::Unsupported;
            document.message = "atlas alias conflicts with or points to a missing frame";
            return document;
        }
    }

    document.status = atr::InventoryStatus::Ready;
    return document;
}

} // namespace

namespace atr {

InventoryDocument readAtlasInventory(std::filesystem::path const& path) {
    try {
        auto snapshot = readSnapshot(path);
        if (!snapshot) {
            return result(InventoryStatus::Retry,
                "property list is missing, busy, empty, or over 256 MiB");
        }

        auto document = parseInventory(path, *snapshot);
        // The final public check catches a writer which replaced the path
        // after the snapshot read and before parsing completed.
        auto after = fileVersion(path);
        if (!after.exists || after != snapshot->version) {
            return result(InventoryStatus::Retry,
                "property list changed while it was being parsed");
        }
        document.version = after;
        return document;
    } catch (std::bad_alloc const&) {
        return result(InventoryStatus::Retry, "not enough memory for property list inventory");
    } catch (...) {
        return result(InventoryStatus::Retry, "unexpected property list inventory failure");
    }
}

AtlasInventoryWorker::AtlasInventoryWorker()
    : m_thread(&AtlasInventoryWorker::run, this) {}

AtlasInventoryWorker::~AtlasInventoryWorker() {
    {
        std::lock_guard lock(m_mutex);
        m_stopping = true;
        ++m_epoch;
        m_pending.reset();
        m_ready.reset();
    }
    m_wake.notify_all();
    if (m_thread.joinable()) m_thread.join();
}

bool AtlasInventoryWorker::request(
    std::filesystem::path path, std::uint64_t generation) {
    if (path.empty()) return false;
    try {
        {
            std::lock_guard lock(m_mutex);
            if (m_stopping) return false;
            ++m_epoch;
            Pending pending;
            pending.path = std::move(path);
            pending.generation = generation;
            pending.epoch = m_epoch;
            pending.kind = Pending::Kind::Atlas;
            m_pending = std::move(pending);
            m_ready.reset();
        }
    } catch (...) {
        return false;
    }
    m_wake.notify_one();
    return true;
}

bool AtlasInventoryWorker::requestVersions(
    std::vector<std::filesystem::path> paths, std::uint64_t generation) {
    if (paths.empty()) return false;
    try {
        {
            std::lock_guard lock(m_mutex);
            if (m_stopping) return false;
            ++m_epoch;
            Pending pending;
            pending.generation = generation;
            pending.epoch = m_epoch;
            pending.paths = std::move(paths);
            pending.kind = Pending::Kind::Versions;
            m_pending = std::move(pending);
            m_ready.reset();
        }
    } catch (...) {
        return false;
    }
    m_wake.notify_one();
    return true;
}

std::optional<InventoryWorkResult> AtlasInventoryWorker::takeReady() {
    std::lock_guard lock(m_mutex);
    if (!m_ready) return std::nullopt;
    auto ready = std::move(m_ready);
    m_ready.reset();
    return ready;
}

void AtlasInventoryWorker::clear() {
    {
        std::lock_guard lock(m_mutex);
        ++m_epoch;
        m_pending.reset();
        m_ready.reset();
    }
    m_wake.notify_all();
}

void AtlasInventoryWorker::run() noexcept {
    try {
        for (;;) {
            Pending pending;
            {
                std::unique_lock lock(m_mutex);
                m_wake.wait(lock, [this] { return m_stopping || m_pending.has_value(); });
                if (m_stopping) return;
                pending = std::move(*m_pending);
                m_pending.reset();
            }

            InventoryWorkResult ready;
            ready.kind = pending.kind == Pending::Kind::Versions
                ? InventoryWorkResult::Kind::Versions
                : InventoryWorkResult::Kind::Atlas;
            ready.path = pending.path;
            ready.generation = pending.generation;
            if (pending.kind == Pending::Kind::Versions) {
                ready.versions.reserve(pending.paths.size());
                for (auto const& path : pending.paths) {
                    ready.versions.emplace_back(path, fileVersion(path));
                }
            } else {
                ready.document = readAtlasInventory(pending.path);
            }

            std::lock_guard lock(m_mutex);
            if (m_stopping || pending.epoch != m_epoch) continue;
            m_ready = std::move(ready);
        }
    } catch (...) {
        std::lock_guard lock(m_mutex);
        m_stopping = true;
        m_pending.reset();
        m_ready.reset();
    }
}

} // namespace atr
