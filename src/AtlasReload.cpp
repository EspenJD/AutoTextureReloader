#include "AtlasReload.hpp"

#include <Geode/utils/cocos.hpp>
#include <Geode/utils/string.hpp>

#include <Windows.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <map>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

using namespace cocos2d;

namespace {

using Path = std::filesystem::path;
using atr::AtlasResult;

struct AtlasDocument {
    geode::Ref<CCDictionary> root;
    CCDictionary* frames = nullptr;
    CCDictionary* metadata = nullptr;
    int format = 0;
};

struct FileSnapshotLock {
    HANDLE handle = INVALID_HANDLE_VALUE;

    ~FileSnapshotLock() {
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    }

    bool open(Path const& path) {
        handle = CreateFileW(
            path.c_str(), GENERIC_READ, FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
            nullptr
        );
        return handle != INVALID_HANDLE_VALUE;
    }
};

bool readSnapshot(Path const& path, FileSnapshotLock& lock, std::vector<unsigned char>& bytes) {
    if (!lock.open(path)) return false;
    LARGE_INTEGER size{};
    constexpr LONGLONG maxBytes = 256LL * 1024 * 1024;
    if (!GetFileSizeEx(lock.handle, &size) || size.QuadPart <= 0 || size.QuadPart > maxBytes
        || size.QuadPart > std::numeric_limits<DWORD>::max()) {
        return false;
    }
    bytes.resize(static_cast<std::size_t>(size.QuadPart));
    DWORD read = 0;
    return ReadFile(lock.handle, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr)
        && read == bytes.size();
}

class NoopSaxDelegator final : public CCSAXDelegator {
public:
    void startElement(void*, char const*, char const**) override {}
    void endElement(void*, char const*) override {}
    void textHandler(void*, char const*, int) override {}
};

bool isBinaryPlist(std::vector<unsigned char> const& bytes) {
    constexpr std::string_view magic = "bplist00";
    return bytes.size() >= magic.size()
        && std::equal(magic.begin(), magic.end(), bytes.begin());
}

bool isXmlPlist(std::vector<unsigned char> const& bytes) {
    std::size_t offset = 0;
    if (bytes.size() >= 3 && bytes[0] == 0xef && bytes[1] == 0xbb && bytes[2] == 0xbf) {
        offset = 3;
    }
    while (offset < bytes.size()) {
        auto c = bytes[offset];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') break;
        ++offset;
    }
    return offset < bytes.size() && bytes[offset] == '<';
}

bool validXml(std::vector<unsigned char> const& bytes) {
    if (bytes.size() > std::numeric_limits<unsigned int>::max()) return false;
    if (std::find(bytes.begin(), bytes.end(), static_cast<unsigned char>(0)) != bytes.end()) {
        return false;
    }
    NoopSaxDelegator delegator;
    CCSAXParser parser;
    if (!parser.init("UTF-8")) return false;
    parser.setDelegator(&delegator);
    return parser.parse(reinterpret_cast<char const*>(bytes.data()),
        static_cast<unsigned int>(bytes.size()));
}

AtlasResult failure(atr::AtlasStatus status, std::string message) {
    return {status, std::move(message)};
}

bool readString(CCObject* object, std::string& value) {
    auto string = dynamic_cast<CCString*>(object);
    if (!string) return false;
    value = string->getCString();
    return true;
}

bool readNumber(CCObject* object, double& value) {
    if (auto integer = dynamic_cast<CCInteger*>(object)) {
        value = integer->getValue();
        return true;
    }
    if (auto real = dynamic_cast<CCFloat*>(object)) {
        value = real->getValue();
        return std::isfinite(value);
    }
    if (auto real = dynamic_cast<CCDouble*>(object)) {
        value = real->getValue();
        return std::isfinite(value);
    }
    if (auto string = dynamic_cast<CCString*>(object)) {
        auto text = std::string(string->getCString());
        if (text.empty()) return false;
        char* end = nullptr;
        errno = 0;
        auto parsed = std::strtod(text.c_str(), &end);
        if (errno == ERANGE || end == text.c_str()) return false;
        while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') ++end;
        if (*end != '\0' || !std::isfinite(parsed)) return false;
        value = parsed;
        return true;
    }
    return false;
}

bool readBoolean(CCObject* object, bool& value) {
    if (auto boolean = dynamic_cast<CCBool*>(object)) {
        value = boolean->getValue();
        return true;
    }
    if (auto string = dynamic_cast<CCString*>(object)) {
        std::string text = string->getCString();
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        if (text == "true" || text == "1") {
            value = true;
            return true;
        }
        if (text == "false" || text == "0") {
            value = false;
            return true;
        }
    }
    return false;
}

bool readInteger(CCObject* object, int& value) {
    double number = 0;
    if (!readNumber(object, number)
        || number < std::numeric_limits<int>::min()
        || number > std::numeric_limits<int>::max()
        || std::floor(number) != number) {
        return false;
    }
    value = static_cast<int>(number);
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

    bool number(float& value) {
        skipWhitespace();
        if (m_position >= m_text.size()) return false;

        auto remaining = std::string(m_text.substr(m_position));
        char* end = nullptr;
        errno = 0;
        auto parsed = std::strtod(remaining.c_str(), &end);
        if (errno == ERANGE || end == remaining.c_str() || !std::isfinite(parsed)) return false;
        auto consumed = static_cast<std::size_t>(end - remaining.c_str());
        if (consumed == 0 || parsed < -std::numeric_limits<float>::max()
            || parsed > std::numeric_limits<float>::max()) {
            return false;
        }
        m_position += consumed;
        value = static_cast<float>(parsed);
        return std::isfinite(value);
    }

    bool done() {
        skipWhitespace();
        return m_position == m_text.size();
    }

private:
    void skipWhitespace() {
        while (m_position < m_text.size()) {
            auto c = m_text[m_position];
            if (c != ' ' && c != '\t' && c != '\r' && c != '\n') break;
            ++m_position;
        }
    }

    std::string_view m_text;
    std::size_t m_position = 0;
};

bool parsePoint(std::string_view text, CCPoint& point) {
    NumberReader reader(text);
    float x = 0;
    float y = 0;
    if (!reader.punctuation('{') || !reader.number(x) || !reader.punctuation(',')
        || !reader.number(y) || !reader.punctuation('}') || !reader.done()) {
        return false;
    }
    point = CCPointMake(x, y);
    return true;
}

bool parseSize(std::string_view text, CCSize& size) {
    NumberReader reader(text);
    float width = 0;
    float height = 0;
    if (!reader.punctuation('{') || !reader.number(width) || !reader.punctuation(',')
        || !reader.number(height) || !reader.punctuation('}') || !reader.done()) {
        return false;
    }
    size = CCSizeMake(width, height);
    return true;
}

bool parseRect(std::string_view text, CCRect& rect) {
    NumberReader reader(text);
    float x = 0;
    float y = 0;
    float width = 0;
    float height = 0;
    if (!reader.punctuation('{') || !reader.punctuation('{') || !reader.number(x)
        || !reader.punctuation(',') || !reader.number(y) || !reader.punctuation('}')
        || !reader.punctuation(',') || !reader.punctuation('{') || !reader.number(width)
        || !reader.punctuation(',') || !reader.number(height) || !reader.punctuation('}')
        || !reader.punctuation('}') || !reader.done()) {
        return false;
    }
    rect = CCRectMake(x, y, width, height);
    return true;
}

bool validSize(CCSize size) {
    return std::isfinite(size.width) && std::isfinite(size.height)
        && size.width > 0.f && size.height > 0.f;
}

bool validRect(CCRect rect, int textureWidth, int textureHeight) {
    constexpr float epsilon = .001f;
    if (!std::isfinite(rect.origin.x) || !std::isfinite(rect.origin.y)
        || !std::isfinite(rect.size.width) || !std::isfinite(rect.size.height)
        || rect.origin.x < -epsilon || rect.origin.y < -epsilon
        || rect.size.width <= epsilon || rect.size.height <= epsilon) {
        return false;
    }
    return rect.origin.x + rect.size.width <= static_cast<float>(textureWidth) + epsilon
        && rect.origin.y + rect.size.height <= static_cast<float>(textureHeight) + epsilon;
}

AtlasResult loadDocument(Path const& path, AtlasDocument& document) {
    auto pathText = geode::utils::string::pathToString(path);
    std::replace(pathText.begin(), pathText.end(), '\\', '/');
    FileSnapshotLock lock;
    std::vector<unsigned char> snapshot;
    if (!readSnapshot(path, lock, snapshot)) {
        return failure(atr::AtlasStatus::Retry, "property list is missing, busy, empty, or over 256 MiB");
    }
    if (!isBinaryPlist(snapshot) && !isXmlPlist(snapshot)) {
        return failure(atr::AtlasStatus::Retry, "property list is not XML or binary plist data");
    }
    if (isXmlPlist(snapshot) && !validXml(snapshot)) {
        return failure(atr::AtlasStatus::Retry, "property list XML is incomplete or malformed");
    }

    // Keep the read lock alive while Cocos opens the same path. Denying write
    // and delete sharing prevents an in-place save or atomic replacement from
    // changing what the native parser sees after the validated read.
    auto raw = CCDictionary::createWithContentsOfFileThreadSafe(pathText.c_str());
    if (!raw) {
        return failure(atr::AtlasStatus::Retry, "property list is missing, busy, or invalid");
    }
    document.root = geode::Ref<CCDictionary>::adopt(raw);

    auto framesObject = document.root->objectForKey("frames");
    if (!framesObject) {
        return failure(atr::AtlasStatus::NotAtlas, "property list has no frames dictionary");
    }
    document.frames = dynamic_cast<CCDictionary*>(framesObject);
    if (!document.frames) {
        return failure(atr::AtlasStatus::Unsupported, "atlas frames value is not a dictionary");
    }
    if (document.frames->count() != 0
        && document.frames->m_eDictType != CCDictionary::kCCDictStr) {
        return failure(atr::AtlasStatus::Unsupported, "atlas frame names are not strings");
    }

    auto metadataObject = document.root->objectForKey("metadata");
    if (metadataObject) {
        document.metadata = dynamic_cast<CCDictionary*>(metadataObject);
        if (!document.metadata) {
            return failure(atr::AtlasStatus::Unsupported, "atlas metadata value is not a dictionary");
        }
        auto formatObject = document.metadata->objectForKey("format");
        if (formatObject && !readInteger(formatObject, document.format)) {
            return failure(atr::AtlasStatus::Unsupported, "atlas metadata format is not an integer");
        }
    }
    if (document.format < 0 || document.format > 3) {
        return failure(atr::AtlasStatus::Unsupported, fmt::format(
            "atlas format {} is outside the supported 0-3 range", document.format));
    }
    return {atr::AtlasStatus::Prepared, {}};
}

AtlasResult textureNameFromDocument(
    AtlasDocument const& document,
    Path const& plistPath,
    Path& texturePath,
    std::string& textureFileName
) {
    textureFileName.clear();
    if (document.metadata) {
        auto textureObject = document.metadata->objectForKey("textureFileName");
        if (textureObject && !readString(textureObject, textureFileName)) {
            return failure(atr::AtlasStatus::Unsupported, "atlas textureFileName is not a string");
        }
        if (textureFileName.empty()) {
            auto realObject = document.metadata->objectForKey("realTextureFileName");
            if (realObject && !readString(realObject, textureFileName)) {
                return failure(atr::AtlasStatus::Unsupported, "atlas realTextureFileName is not a string");
            }
        }
    }
    if (textureFileName.empty()) {
        auto fallback = plistPath;
        fallback.replace_extension(".png");
        textureFileName = geode::utils::string::pathToString(fallback.filename());
    }

    texturePath = atr::resolveAtlasTexturePath(plistPath, textureFileName);
    return {atr::AtlasStatus::Prepared, {}};
}

bool readAliases(
    CCDictionary* frameDictionary,
    std::string const& canonicalName,
    std::map<std::string, std::string, std::less<>>& aliases,
    std::string& error
) {
    auto aliasesObject = frameDictionary->objectForKey("aliases");
    if (!aliasesObject) return true;
    auto aliasesArray = dynamic_cast<CCArray*>(aliasesObject);
    if (!aliasesArray) {
        error = fmt::format("aliases for '{}' are not an array", canonicalName);
        return false;
    }
    for (unsigned int index = 0; index < aliasesArray->count(); ++index) {
        auto aliasObject = aliasesArray->objectAtIndex(index);
        std::string alias;
        if (!readString(aliasObject, alias) || alias.empty()) {
            error = fmt::format("atlas alias {} for '{}' is not a non-empty string", index, canonicalName);
            return false;
        }
        if (!aliases.emplace(alias, canonicalName).second) {
            error = fmt::format("atlas alias '{}' is declared more than once", alias);
            return false;
        }
    }
    return true;
}

bool readNumberValue(CCDictionary* dictionary, char const* key, double& value) {
    return readNumber(dictionary->objectForKey(key), value);
}

AtlasResult makePreparedFrame(
    int format,
    CCDictionary* frameDictionary,
    CCTexture2D* texture,
    int textureWidth,
    int textureHeight,
    std::string const& frameName,
    geode::Ref<CCSpriteFrame>& result
) {
    CCRect rect;
    CCPoint offset;
    CCSize originalSize;
    bool rotated = false;

    if (format == 0) {
        double x = 0;
        double y = 0;
        double width = 0;
        double height = 0;
        double offsetX = 0;
        double offsetY = 0;
        if (!readNumberValue(frameDictionary, "x", x)
            || !readNumberValue(frameDictionary, "y", y)
            || !readNumberValue(frameDictionary, "width", width)
            || !readNumberValue(frameDictionary, "height", height)
            || !readNumberValue(frameDictionary, "offsetX", offsetX)
            || !readNumberValue(frameDictionary, "offsetY", offsetY)) {
            return failure(atr::AtlasStatus::Unsupported, fmt::format(
                "format 0 frame '{}' is missing numeric geometry", frameName));
        }
        double originalWidth = width;
        double originalHeight = height;
        // Cocos accepts missing original dimensions in legacy files and emits
        // a warning. Keep that compatibility while ensuring a usable frame.
        if (auto object = frameDictionary->objectForKey("originalWidth")) {
            if (!readNumber(object, originalWidth)) {
                return failure(atr::AtlasStatus::Unsupported, fmt::format(
                    "format 0 frame '{}' has invalid originalWidth", frameName));
            }
        }
        if (auto object = frameDictionary->objectForKey("originalHeight")) {
            if (!readNumber(object, originalHeight)) {
                return failure(atr::AtlasStatus::Unsupported, fmt::format(
                    "format 0 frame '{}' has invalid originalHeight", frameName));
            }
        }
        originalWidth = std::abs(originalWidth);
        originalHeight = std::abs(originalHeight);
        if (originalWidth <= 0 || originalHeight <= 0) {
            originalWidth = width;
            originalHeight = height;
        }
        rect = CCRectMake(
            static_cast<float>(x), static_cast<float>(y),
            static_cast<float>(width), static_cast<float>(height)
        );
        offset = CCPointMake(static_cast<float>(offsetX), static_cast<float>(offsetY));
        originalSize = CCSizeMake(
            static_cast<float>(originalWidth), static_cast<float>(originalHeight)
        );
    } else if (format == 1 || format == 2) {
        std::string frameText;
        std::string offsetText;
        std::string sourceSizeText;
        if (!readString(frameDictionary->objectForKey("frame"), frameText)
            || !readString(frameDictionary->objectForKey("offset"), offsetText)
            || !readString(frameDictionary->objectForKey("sourceSize"), sourceSizeText)
            || !parseRect(frameText, rect)
            || !parsePoint(offsetText, offset)
            || !parseSize(sourceSizeText, originalSize)) {
            return failure(atr::AtlasStatus::Unsupported, fmt::format(
                "format {} frame '{}' has invalid frame/offset/sourceSize", format, frameName));
        }
        if (format == 2) {
            auto rotatedObject = frameDictionary->objectForKey("rotated");
            if (rotatedObject && !readBoolean(rotatedObject, rotated)) {
                return failure(atr::AtlasStatus::Unsupported, fmt::format(
                    "format 2 frame '{}' has invalid rotated value", frameName));
            }
        }
    } else {
        std::string spriteSizeText;
        std::string spriteOffsetText;
        std::string spriteSourceSizeText;
        std::string textureRectText;
        if (!readString(frameDictionary->objectForKey("spriteSize"), spriteSizeText)
            || !readString(frameDictionary->objectForKey("spriteOffset"), spriteOffsetText)
            || !readString(frameDictionary->objectForKey("spriteSourceSize"), spriteSourceSizeText)
            || !readString(frameDictionary->objectForKey("textureRect"), textureRectText)) {
            return failure(atr::AtlasStatus::Unsupported, fmt::format(
                "format 3 frame '{}' is missing geometry", frameName));
        }
        CCSize spriteSize;
        CCRect textureRect;
        if (!parseSize(spriteSizeText, spriteSize)
            || !parsePoint(spriteOffsetText, offset)
            || !parseSize(spriteSourceSizeText, originalSize)
            || !parseRect(textureRectText, textureRect)) {
            return failure(atr::AtlasStatus::Unsupported, fmt::format(
                "format 3 frame '{}' has invalid geometry", frameName));
        }
        rect = CCRectMake(textureRect.origin.x, textureRect.origin.y,
            spriteSize.width, spriteSize.height);
        auto rotatedObject = frameDictionary->objectForKey("textureRotated");
        if (rotatedObject && !readBoolean(rotatedObject, rotated)) {
            return failure(atr::AtlasStatus::Unsupported, fmt::format(
                "format 3 frame '{}' has invalid textureRotated value", frameName));
        }
        if (!validSize(textureRect.size)) {
            return failure(atr::AtlasStatus::Unsupported, fmt::format(
                "format 3 frame '{}' has an empty textureRect", frameName));
        }
    }

    auto packedRect = rect;
    if (rotated) std::swap(packedRect.size.width, packedRect.size.height);
    if (!validRect(packedRect, textureWidth, textureHeight) || !validSize(originalSize)) {
        return failure(atr::AtlasStatus::Unsupported, fmt::format(
            "atlas frame '{}' lies outside the {}x{} texture", frameName, textureWidth, textureHeight));
    }

    auto frame = CCSpriteFrame::createWithTexture(texture, rect, rotated, offset, originalSize);
    if (!frame) {
        return failure(atr::AtlasStatus::Retry, fmt::format(
            "could not create atlas frame '{}'", frameName));
    }
    // Geometry Dash's CCSprite hooks can recover a frame name from a frame
    // object after an animation switches frames. Preserve that name on newly
    // prepared objects so animations remain discoverable by the refresh pass.
    frame->setFrameName(frameName.c_str());
    result = geode::Ref<CCSpriteFrame>(frame);
    return {atr::AtlasStatus::Prepared, {}};
}

void copyFrameContents(CCSpriteFrame* destination, CCSpriteFrame* source) {
    destination->setRectInPixels(source->getRectInPixels());
    destination->setOffsetInPixels(source->getOffsetInPixels());
    destination->setOriginalSizeInPixels(source->getOriginalSizeInPixels());
    destination->setRotated(source->isRotated());
    destination->setTexture(source->getTexture());
    destination->m_strTextureFilename = source->m_strTextureFilename;
    destination->setFrameName(source->getFrameName());
}

bool sameFrameContents(CCSpriteFrame* lhs, CCSpriteFrame* rhs) {
    if (!lhs || !rhs) return false;
    auto a = lhs->getRectInPixels();
    auto b = rhs->getRectInPixels();
    auto ao = lhs->getOffsetInPixels();
    auto bo = rhs->getOffsetInPixels();
    auto as = lhs->getOriginalSizeInPixels();
    auto bs = rhs->getOriginalSizeInPixels();
    auto equal = [](float x, float y) { return x == y; };
    return lhs->getTexture() == rhs->getTexture()
        && lhs->isRotated() == rhs->isRotated()
        && equal(a.origin.x, b.origin.x) && equal(a.origin.y, b.origin.y)
        && equal(a.size.width, b.size.width) && equal(a.size.height, b.size.height)
        && equal(ao.x, bo.x) && equal(ao.y, bo.y)
        && equal(as.width, bs.width) && equal(as.height, bs.height);
}

CCSpriteFrame* frameObject(CCDictionary* frames, std::string const& name) {
    return dynamic_cast<CCSpriteFrame*>(frames->objectForKey(name.c_str()));
}

// Resolve an owned frame without trusting a raw pointer after the cache has
// evicted its dictionary entry. The weak identity map is authoritative. A
// missing or expired weak identity is deliberately treated as unowned: the
// raw address may have been reused by an unrelated frame.
geode::Ref<CCSpriteFrame> safeFrameReference(
    atr::AtlasOwnership const& ownership,
    std::string const& name
) {
    if (auto found = ownership.frameRefs.find(name);
        found != ownership.frameRefs.end()) {
        return found->second.lock();
    }
    return nullptr;
}

std::string aliasTarget(CCDictionary* aliases, std::string const& name) {
    auto string = dynamic_cast<CCString*>(aliases->objectForKey(name.c_str()));
    return string ? std::string(string->getCString()) : std::string();
}

bool sameAlias(CCDictionary* aliases, std::string const& name, std::string const& target) {
    auto object = aliases->objectForKey(name.c_str());
    if (!object) return false;
    auto string = dynamic_cast<CCString*>(object);
    return string && std::string(string->getCString()) == target;
}

AtlasResult validateCommitDictionaries(
    atr::PreparedAtlas const& prepared,
    atr::AtlasOwnership const& previous,
    CCDictionary* frameDictionary,
    CCDictionary* aliasDictionary,
    std::vector<geode::Ref<CCSpriteFrame>>& ephemeralRefs
) {
    // Preflight every collision before mutating either global dictionary. A
    // name is safe to replace only when the previous successful transaction
    // still owns the exact object currently in the cache.
    for (auto const& [name, frame] : prepared.frames) {
        if (!frame) {
            return failure(atr::AtlasStatus::Unsupported, fmt::format(
                "atlas frame '{}' has no prepared frame object", name));
        }
        auto rawExisting = frameDictionary->objectForKey(name.c_str());
        if (rawExisting) {
            auto existing = dynamic_cast<CCSpriteFrame*>(rawExisting);
            auto owned = safeFrameReference(previous, name);
            if (owned) ephemeralRefs.push_back(owned);
            if (!existing || !owned || owned.data() != existing) {
                return failure(atr::AtlasStatus::Unsupported, fmt::format(
                    "atlas frame '{}' belongs to another resource", name));
            }
        }
        if (aliasDictionary->objectForKey(name.c_str())) {
            auto alias = previous.aliases.find(name);
            if (alias == previous.aliases.end()
                || !sameAlias(aliasDictionary, name, alias->second)) {
                return failure(atr::AtlasStatus::Unsupported, fmt::format(
                    "atlas frame '{}' conflicts with another alias", name));
            }
        }
    }

    for (auto const& [alias, target] : prepared.aliases) {
        if (!prepared.frames.contains(target)) {
            return failure(atr::AtlasStatus::Unsupported, fmt::format(
                "atlas alias '{}' points to missing frame '{}'", alias, target));
        }
        if (auto rawExisting = frameDictionary->objectForKey(alias.c_str())) {
            auto existing = dynamic_cast<CCSpriteFrame*>(rawExisting);
            auto owned = safeFrameReference(previous, alias);
            if (owned) ephemeralRefs.push_back(owned);
            if (!existing || !owned || owned.data() != existing
                || prepared.frames.contains(alias)) {
                return failure(atr::AtlasStatus::Unsupported, fmt::format(
                    "atlas alias '{}' conflicts with another frame", alias));
            }
        }
        if (aliasDictionary->objectForKey(alias.c_str())) {
            auto old = previous.aliases.find(alias);
            if (old == previous.aliases.end()
                || !sameAlias(aliasDictionary, alias, old->second)) {
                return failure(atr::AtlasStatus::Unsupported, fmt::format(
                    "atlas alias '{}' belongs to another resource", alias));
            }
        }
    }
    return {atr::AtlasStatus::Prepared, {}};
}

} // namespace

namespace atr {

std::filesystem::path resolveAtlasTexturePath(Path const& plistPath, std::string const& textureFileName) {
    Path texturePath;
    auto relative = Path(geode::utils::string::utf8ToWide(textureFileName));
    if (relative.is_absolute()) {
        texturePath = relative.lexically_normal();
        return texturePath;
    }

    // Cocos resolves metadata names through its relative-file helper. It can
    // select Geometry Dash's active -hd/-uhd resolution; use that path when it
    // resolves to a real file, and retain a deterministic plist-relative path
    // while the replacement is temporarily missing or being renamed.
    auto fallback = (plistPath.parent_path() / relative).lexically_normal();
    texturePath = fallback;
    if (auto fileUtils = CCFileUtils::sharedFileUtils()) {
        auto plistText = geode::utils::string::pathToString(plistPath);
        std::replace(plistText.begin(), plistText.end(), '\\', '/');
        auto resolved = fileUtils->fullPathFromRelativeFile(textureFileName.c_str(), plistText.c_str());
        if (resolved && *resolved) {
            auto candidate = Path(geode::utils::string::utf8ToWide(resolved));
            std::error_code ec;
            auto exists = [&ec](Path const& path) {
                ec.clear();
                return std::filesystem::is_regular_file(path, ec);
            };
            if (candidate.is_absolute() && exists(candidate)) {
                texturePath = candidate.lexically_normal();
            } else if (!candidate.is_absolute() && exists(candidate)) {
                texturePath = std::filesystem::absolute(candidate, ec).lexically_normal();
            } else if (!candidate.is_absolute() && exists(plistPath.parent_path() / candidate)) {
                texturePath = (plistPath.parent_path() / candidate).lexically_normal();
            }
        }
    }
    return texturePath;
}

AtlasResult readAtlasTexturePath(
    std::filesystem::path const& plistPath,
    std::filesystem::path& texturePath,
    std::string& textureFileName
) {
    AtlasDocument document;
    auto loaded = loadDocument(plistPath, document);
    if (loaded.status != AtlasStatus::Prepared) return loaded;
    return textureNameFromDocument(document, plistPath, texturePath, textureFileName);
}

AtlasResult validateAtlasCommit(
    PreparedAtlas const& prepared,
    AtlasOwnership const& previous
) {
    auto cache = CCSpriteFrameCache::sharedSpriteFrameCache();
    if (!cache || !cache->m_pSpriteFrames || !cache->m_pSpriteFramesAliases) {
        return failure(AtlasStatus::Retry, "sprite frame cache is unavailable");
    }
    std::vector<geode::Ref<CCSpriteFrame>> ephemeralRefs;
    return validateCommitDictionaries(
        prepared, previous, cache->m_pSpriteFrames, cache->m_pSpriteFramesAliases,
        ephemeralRefs
    );
}

AtlasResult prepareAtlas(
    std::filesystem::path const& plistPath,
    CCTexture2D* texture,
    PreparedAtlas& out
) {
    if (!texture) return failure(AtlasStatus::Unsupported, "atlas texture is unavailable");
    return prepareAtlas(plistPath, texture, texture->getPixelsWide(), texture->getPixelsHigh(), out);
}

AtlasResult prepareAtlas(
    std::filesystem::path const& plistPath,
    CCTexture2D* texture,
    int textureWidth,
    int textureHeight,
    PreparedAtlas& out
) {
    if (!texture) return failure(AtlasStatus::Unsupported, "atlas texture is unavailable");
    if (textureWidth <= 0 || textureHeight <= 0) {
        return failure(AtlasStatus::Unsupported, "atlas texture dimensions are invalid");
    }

    AtlasDocument document;
    auto loaded = loadDocument(plistPath, document);
    if (loaded.status != AtlasStatus::Prepared) return loaded;

    PreparedAtlas candidate;
    candidate.plistPath = plistPath;
    candidate.format = document.format;
    candidate.textureWidth = textureWidth;
    candidate.textureHeight = textureHeight;
    auto textureResult = textureNameFromDocument(
        document, plistPath, candidate.texturePath, candidate.textureFileName
    );
    if (textureResult.status != AtlasStatus::Prepared) return textureResult;

    for (auto [nameView, object] : geode::cocos::CCDictionaryExt<
        std::string_view, CCObject*, false>(document.frames)) {
        std::string frameName(nameView);
        if (frameName.empty()) {
            return failure(AtlasStatus::Unsupported, "atlas contains an empty frame name");
        }
        auto frameDictionary = dynamic_cast<CCDictionary*>(object);
        if (!frameDictionary) {
            return failure(AtlasStatus::Unsupported, fmt::format(
                "atlas frame '{}' is not a dictionary", frameName));
        }
        geode::Ref<CCSpriteFrame> frame;
        auto result = makePreparedFrame(
            document.format, frameDictionary, texture, textureWidth, textureHeight,
            frameName, frame
        );
        if (result.status != AtlasStatus::Prepared) return result;
        auto const canonicalName = frameName;
        candidate.frames.emplace(std::move(frameName), std::move(frame));

        std::string aliasError;
        if (!readAliases(frameDictionary, canonicalName,
            candidate.aliases, aliasError)) {
            return failure(AtlasStatus::Unsupported, std::move(aliasError));
        }
    }

    for (auto const& [alias, target] : candidate.aliases) {
        if (candidate.frames.contains(alias)) {
            return failure(AtlasStatus::Unsupported, fmt::format(
                "atlas alias '{}' conflicts with a frame name", alias));
        }
        if (alias == target) {
            return failure(AtlasStatus::Unsupported, fmt::format(
                "atlas alias '{}' points to itself", alias));
        }
    }

    out = std::move(candidate);
    return {AtlasStatus::Prepared, {}};
}

AtlasResult commitAtlas(
    PreparedAtlas const& prepared,
    AtlasOwnership const& previous,
    AtlasOwnership& current,
    AtlasCommitReport& report
) {
    report = {};
    auto cache = CCSpriteFrameCache::sharedSpriteFrameCache();
    if (!cache || !cache->m_pSpriteFrames || !cache->m_pSpriteFramesAliases) {
        return failure(AtlasStatus::Retry, "sprite frame cache is unavailable");
    }
    auto frameDictionary = cache->m_pSpriteFrames;
    auto aliasDictionary = cache->m_pSpriteFramesAliases;

    // Keep every old frame resolved through frameRefs alive for the complete
    // validation and mutation transaction. A cache removal can otherwise drop
    // the last strong reference between the removal and report construction.
    std::vector<geode::Ref<CCSpriteFrame>> ephemeralRefs;
    auto valid = validateCommitDictionaries(
        prepared, previous, frameDictionary, aliasDictionary, ephemeralRefs);
    if (valid.status != AtlasStatus::Prepared) {
        return valid;
    }

    // Remove only identities this plist owned. This also handles changing a
    // canonical frame name into an alias in one atomic transaction.
    for (auto const& [name, ignoredFrame] : previous.frames) {
        (void)ignoredFrame;
        auto oldReference = safeFrameReference(previous, name);
        if (!oldReference) continue;
        ephemeralRefs.push_back(oldReference);

        auto existing = frameObject(frameDictionary, name);
        if (prepared.frames.contains(name)) continue;

        // Existing CCSprite/CCAnimation objects can retain this frame after
        // it leaves the cache. Clear only its geometry while its old texture
        // remains attached, so a late animation callback can still bind a
        // valid texture without sampling a new region. This remains safe when
        // the cache entry is already gone; only remove a dictionary entry if
        // it still names this exact owned frame.
        auto* oldFrame = oldReference.data();
        if (existing && existing != oldFrame) {
            // Another owner has installed a different object under this name.
            // Blank our retained old identity, but never touch the replacement.
            existing = nullptr;
        }
        oldFrame->setRectInPixels(CCRect{});
        oldFrame->setOffsetInPixels(CCPoint{});
        oldFrame->setOriginalSizeInPixels(CCSize{});
        oldFrame->setRotated(false);
        report.frames.emplace_back(
            name, std::move(oldReference), geode::Ref<CCSpriteFrame>{});
        if (existing == oldFrame) frameDictionary->removeObjectForKey(name.c_str());
    }
    for (auto const& [name, target] : previous.aliases) {
        if (sameAlias(aliasDictionary, name, target) && !prepared.aliases.contains(name)) {
            aliasDictionary->removeObjectForKey(name.c_str());
            report.aliases.push_back({name, target, {}});
        }
    }

    current = {};
    current.plistPath = prepared.plistPath;
    for (auto const& [name, preparedFrame] : prepared.frames) {
        auto existing = frameObject(frameDictionary, name);
        geode::Ref<CCSpriteFrame> oldReference;
        bool reusedOld = false;
        if (!existing) {
            oldReference = safeFrameReference(previous, name);
            if (oldReference) {
                ephemeralRefs.push_back(oldReference);
                // Preserve the identity retained by unnamed sprites and
                // animations when the cache entry was evicted. The prepared
                // metadata is copied into that safe old object below.
                existing = oldReference.data();
                frameDictionary->setObject(existing, name.c_str());
                reusedOld = true;
            } else {
                frameDictionary->setObject(preparedFrame.data(), name.c_str());
                existing = preparedFrame.data();
                report.frames.push_back({name, nullptr, existing});
            }
        } else {
            auto candidate = preparedFrame.data();
            if (!sameFrameContents(existing, candidate)) {
                copyFrameContents(existing, candidate);
                report.frames.push_back({name, existing, existing});
            }
        }
        if (reusedOld) {
            auto candidate = preparedFrame.data();
            if (!sameFrameContents(existing, candidate)) {
                copyFrameContents(existing, candidate);
                report.frames.push_back({name, existing, existing});
            }
        }
        current.frames.emplace(name, existing);
        current.frameRefs.emplace(name, geode::WeakRef<CCSpriteFrame>(existing));
    }

    for (auto const& [alias, target] : prepared.aliases) {
        auto oldTarget = aliasTarget(aliasDictionary, alias);
        if (oldTarget != target) {
            aliasDictionary->setObject(CCString::create(target.c_str()), alias.c_str());
            report.aliases.push_back({alias, std::move(oldTarget), target});
        }
        current.aliases.emplace(alias, target);
    }

    return {AtlasStatus::Updated, {}};
}

} // namespace atr
