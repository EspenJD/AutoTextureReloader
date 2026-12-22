#include "AtlasDocument.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <optional>

namespace atr {
namespace {

std::uint64_t hashName(std::string_view name) {
    std::uint64_t hash = name.size() * 0x9E3779B97F4A7C15ull;
    auto mix = [&hash](std::uint64_t word) {
        hash = (hash ^ word) * 0xD6E8FEB86659FD93ull;
        hash ^= hash >> 32;
    };
    auto data = name.data();
    auto left = name.size();
    for (; left >= 8; data += 8, left -= 8) {
        std::uint64_t word;
        std::memcpy(&word, data, 8);
        mix(word);
    }
    std::uint64_t tail = 0;
    if (left) std::memcpy(&tail, data, left);
    mix(tail);
    return hash;
}

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

/** Thrown inside the parser only; the message explains the problem to the user. */
struct ParseError {
    ParseStatus status;
    std::string message;
};

[[noreturn]] void malformed() {
    throw ParseError{ParseStatus::Incomplete, "property list XML is incomplete or malformed"};
}
[[noreturn]] void invalid(std::string message) {
    throw ParseError{ParseStatus::Invalid, std::move(message)};
}

/**
 * Forward-only reader for the XML used by property lists. It checks that tags
 * are balanced, so a truncated file is never mistaken for a complete one.
 */
class XmlReader {
public:
    explicit XmlReader(std::string_view text) : m_at(text.data()), m_end(text.data() + text.size()) {
        if (text.starts_with("\xEF\xBB\xBF")) m_at += 3;
    }

    struct Tag {
        std::string_view name;
        bool closing = false; // </name>
        bool empty = false;   // <name/>
    };

    /** The next tag; character data in between is only allowed to be blank. */
    Tag tag() {
        skipMisc();
        return readTag();
    }

    bool atEnd() {
        skipMisc();
        return m_at == m_end;
    }

    /** The text of an element whose opening tag was just read. */
    std::string_view text(Tag const& open, std::string& scratch) {
        if (open.empty) return {};
        auto const start = m_at;
        auto const stop = static_cast<char const*>(std::memchr(m_at, '<', m_end - m_at));
        if (!stop) malformed();
        std::string_view value(start, stop - start);
        m_at = stop;
        // Comments and CDATA sections split the text; plist writers rarely emit them.
        auto const plain = m_end - m_at >= 2 && m_at[1] == '/' && value.find('&') == value.npos;
        if (!plain) {
            scratch.clear();
            appendDecoded(value, scratch);
            while (m_end - m_at >= 2 && m_at[1] == '!') {
                if (starts("<!--")) {
                    skipPast("-->");
                } else if (starts("<![CDATA[")) {
                    m_at += 9;
                    auto const begin = m_at;
                    skipPast("]]>");
                    scratch.append(begin, m_at - 3);
                } else malformed();
                auto const more = static_cast<char const*>(std::memchr(m_at, '<', m_end - m_at));
                if (!more) malformed();
                appendDecoded({m_at, static_cast<std::size_t>(more - m_at)}, scratch);
                m_at = more;
            }
            value = scratch;
        }
        auto const close = readTag();
        if (!close.closing || close.name != open.name) malformed();
        return value;
    }

    /** Skip the rest of an element whose opening tag was just read. */
    void skip(Tag const& open, unsigned depth = 0) {
        if (open.empty) return;
        if (depth > 64) malformed();
        for (;;) {
            auto const stop = static_cast<char const*>(std::memchr(m_at, '<', m_end - m_at));
            if (!stop) malformed();
            m_at = stop;
            if (starts("<!--")) { skipPast("-->"); continue; }
            if (starts("<![CDATA[")) { skipPast("]]>"); continue; }
            auto const tag = readTag();
            if (tag.closing) {
                if (tag.name != open.name) malformed();
                return;
            }
            skip(tag, depth + 1);
        }
    }

private:
    bool starts(std::string_view prefix) const {
        return std::size_t(m_end - m_at) >= prefix.size()
            && !std::memcmp(m_at, prefix.data(), prefix.size());
    }

    void skipPast(std::string_view marker) {
        auto const found = std::string_view(m_at, m_end - m_at).find(marker);
        if (found == std::string_view::npos) malformed();
        m_at += found + marker.size();
    }

    void skipMisc() {
        for (;;) {
            while (m_at != m_end && isSpace(*m_at)) ++m_at;
            if (starts("<!--")) skipPast("-->");
            else if (starts("<?")) skipPast("?>");
            else if (starts("<!DOCTYPE")) skipDoctype();
            else return;
        }
    }

    void skipDoctype() {
        char quote = 0;
        for (int brackets = 0; m_at != m_end; ++m_at) {
            auto const c = *m_at;
            if (quote) { if (c == quote) quote = 0; }
            else if (c == '"' || c == '\'') quote = c;
            else if (c == '[') ++brackets;
            else if (c == ']') --brackets;
            else if (c == '>' && brackets <= 0) { ++m_at; return; }
        }
        malformed();
    }

    Tag readTag() {
        if (m_at == m_end || *m_at != '<') malformed();
        ++m_at;
        Tag tag;
        if (m_at != m_end && *m_at == '/') { tag.closing = true; ++m_at; }
        auto const start = m_at;
        while (m_at != m_end && !isSpace(*m_at) && *m_at != '>' && *m_at != '/') ++m_at;
        tag.name = {start, static_cast<std::size_t>(m_at - start)};
        if (tag.name.empty() || tag.name.find('<') != tag.name.npos) malformed();
        char quote = 0;
        for (; m_at != m_end; ++m_at) {
            auto const c = *m_at;
            if (quote) { if (c == quote) quote = 0; }
            else if (c == '"' || c == '\'') quote = c;
            else if (c == '<') malformed();
            else if (c == '>') {
                tag.empty = m_at[-1] == '/' && !tag.closing;
                ++m_at;
                return tag;
            }
        }
        malformed();
    }

    static void appendDecoded(std::string_view text, std::string& out) {
        while (!text.empty()) {
            auto const amp = text.find('&');
            out.append(text.substr(0, amp));
            if (amp == text.npos) return;
            text.remove_prefix(amp + 1);
            auto const end = text.find(';');
            if (end == text.npos || end > 10) malformed();
            auto const entity = text.substr(0, end);
            text.remove_prefix(end + 1);
            if (entity == "amp") out += '&';
            else if (entity == "lt") out += '<';
            else if (entity == "gt") out += '>';
            else if (entity == "quot") out += '"';
            else if (entity == "apos") out += '\'';
            else if (entity.starts_with('#')) appendCharacter(entity.substr(1), out);
            else malformed();
        }
    }

    static void appendCharacter(std::string_view digits, std::string& out) {
        auto const hex = digits.starts_with('x');
        if (hex) digits.remove_prefix(1);
        std::uint32_t code = 0;
        auto const result = std::from_chars(digits.data(), digits.data() + digits.size(), code, hex ? 16 : 10);
        if (result.ec != std::errc{} || result.ptr != digits.data() + digits.size()
            || !code || code > 0x10FFFF || (code >= 0xD800 && code < 0xE000)) malformed();
        if (code < 0x80) {
            out += static_cast<char>(code);
        } else if (code < 0x800) {
            out += static_cast<char>(0xC0 | code >> 6);
            out += static_cast<char>(0x80 | (code & 0x3F));
        } else if (code < 0x10000) {
            out += static_cast<char>(0xE0 | code >> 12);
            out += static_cast<char>(0x80 | (code >> 6 & 0x3F));
            out += static_cast<char>(0x80 | (code & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | code >> 18);
            out += static_cast<char>(0x80 | (code >> 12 & 0x3F));
            out += static_cast<char>(0x80 | (code >> 6 & 0x3F));
            out += static_cast<char>(0x80 | (code & 0x3F));
        }
    }

    char const* m_at;
    char const* m_end;
};

std::string_view trimmed(std::string_view text) {
    while (!text.empty() && isSpace(text.front())) text.remove_prefix(1);
    while (!text.empty() && isSpace(text.back())) text.remove_suffix(1);
    return text;
}

bool parseNumber(std::string_view text, float& value) {
    text = trimmed(text);
    if (text.starts_with('+')) text.remove_prefix(1);
    auto const result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size() && std::isfinite(value);
}

/** Read numbers from Cocos notation such as "{{x,y},{w,h}}", whose shape must match exactly. */
template <std::size_t Count>
bool parseTuple(std::string_view text, std::string_view shape, float (&values)[Count]) {
    auto at = text.data();
    auto const end = at + text.size();
    std::size_t count = 0;
    for (auto const expected : shape) {
        while (at != end && isSpace(*at)) ++at;
        if (expected != '#') {
            if (at == end || *at != expected) return false;
            ++at;
            continue;
        }
        if (at != end && *at == '+') ++at;
        auto const result = std::from_chars(at, end, values[count]);
        if (result.ec != std::errc{} || !std::isfinite(values[count])) return false;
        at = result.ptr;
        ++count;
    }
    while (at != end && isSpace(*at)) ++at;
    return at == end;
}

constexpr std::string_view kPairShape = "{#,#}";
constexpr std::string_view kRectShape = "{{#,#},{#,#}}";

bool parseFlag(std::string_view tag, std::string_view text, bool& value) {
    text = trimmed(text);
    if (tag == "true" || text == "true" || text == "YES" || text == "yes" || text == "1") value = true;
    else if (tag == "false" || text == "false" || text == "NO" || text == "no" || text == "0") value = false;
    else return false;
    return true;
}

} // namespace

class AtlasParser {
public:
    ParsedAtlas parse(std::string_view bytes) {
        if (bytes.starts_with("bplist"))
            return {ParseStatus::Invalid, "binary property lists are not supported by Geometry Dash; save it as XML", {}};
        // Preallocated or partially flushed files contain zero bytes.
        if (std::memchr(bytes.data(), 0, bytes.size()))
            return {ParseStatus::Incomplete, "property list contains unwritten data", {}};
        try {
            // Frames come before the metadata naming their format. Guess the
            // format from the end of the file and verify it while parsing.
            int const guess = guessFormat(bytes);
            int const actual = read(bytes, guess);
            if (actual != guess && read(bytes, actual) != actual) malformed();
            if (!m_hasFrames)
                return {ParseStatus::NotAtlas, "property list has no frames dictionary", {}};
            finish();
            return {ParseStatus::Ok, {}, std::move(m_document)};
        } catch (ParseError& error) {
            return {error.status, std::move(error.message), {}};
        }
    }

private:
    using Tag = XmlReader::Tag;

    static int guessFormat(std::string_view bytes) {
        constexpr std::string_view key = "<key>format</key>";
        auto at = bytes.rfind(key);
        if (at == bytes.npos) return 0;
        at = bytes.find('>', at + key.size());
        if (at == bytes.npos || at + 1 >= bytes.size()) return 0;
        auto const digit = bytes[at + 1];
        return digit >= '0' && digit <= '3' ? digit - '0' : 0;
    }

    /** Parse the file as the given frame format; returns the format it declares. */
    int read(std::string_view bytes, int format) {
        m_document = std::make_shared<AtlasDocument>();
        m_document->m_names.reserve(bytes.size() / 16);
        m_document->m_frames.reserve(bytes.size() / 480);
        m_format = format;
        m_declaredFormat = 0;
        m_hasFrames = false;
        m_realTextureName.clear();
        m_frameError.reset();

        XmlReader reader(bytes);
        auto const plist = reader.tag();
        if (plist.closing || plist.name != "plist") malformed();
        if (plist.empty) return 0;
        auto const root = reader.tag();
        if (root.closing) {
            if (root.name != "plist") malformed();
            return 0;
        }
        if (root.name == "dict") {
            readDictionary(reader, root, [&](std::string_view key, Tag const& value) {
                if (key == "frames") readFrames(reader, value);
                else if (key == "metadata") readMetadata(reader, value);
                else reader.skip(value);
            });
        } else reader.skip(root);
        auto const close = reader.tag();
        if (!close.closing || close.name != "plist" || !reader.atEnd()) malformed();
        // A geometry error only counts once the whole file is known to be
        // complete and was read in the right format.
        if (m_frameError && m_declaredFormat == m_format) throw std::move(*m_frameError);
        return m_declaredFormat;
    }

    /** Call visit(key, valueTag) for each entry; visit must consume the value. */
    template <class Visit>
    void readDictionary(XmlReader& reader, Tag const& open, Visit&& visit) {
        if (open.empty) return;
        // Nested dictionaries reuse the buffer, so each level needs its own.
        std::string scratch;
        for (;;) {
            auto const tag = reader.tag();
            if (tag.closing) {
                if (tag.name != open.name) malformed();
                return;
            }
            if (tag.name != "key") malformed();
            auto const key = reader.text(tag, scratch);
            auto const value = reader.tag();
            if (value.closing) malformed();
            visit(key, value);
        }
    }

    void readMetadata(XmlReader& reader, Tag const& open) {
        if (open.name != "dict") invalid("atlas metadata value is not a dictionary");
        std::string scratch;
        readDictionary(reader, open, [&](std::string_view key, Tag const& value) {
            if (key == "format") {
                float number = 0;
                if (!parseNumber(reader.text(value, scratch), number) || number != std::floor(number))
                    invalid("atlas metadata format is not an integer");
                if (number < 0 || number > 3)
                    invalid("atlas format is outside the supported 0-3 range");
                m_declaredFormat = static_cast<int>(number);
            } else if (key == "textureFileName" && value.name == "string") {
                m_document->m_textureName = reader.text(value, scratch);
            } else if (key == "realTextureFileName" && value.name == "string") {
                m_realTextureName = reader.text(value, scratch);
            } else reader.skip(value);
        });
    }

    void readFrames(XmlReader& reader, Tag const& open) {
        if (open.name != "dict") invalid("atlas frames value is not a dictionary");
        m_hasFrames = true;
        readDictionary(reader, open, [&](std::string_view name, Tag const& value) {
            if (name.empty()) invalid("atlas contains an empty frame name");
            if (value.name != "dict") invalid("atlas frame '" + std::string(name) + "' is not a dictionary");
            AtlasDocument::Frame frame;
            store(name, frame.nameOffset, frame.nameLength);
            readFrame(reader, value, frame);
            m_document->m_frames.push_back(frame);
        });
    }

    void readFrame(XmlReader& reader, Tag const& open, AtlasDocument::Frame& frame) {
        // Bits record which required values were present and well formed.
        unsigned seen = 0;
        auto& geometry = frame.geometry;
        float originalWidth = 0, originalHeight = 0;
        float packedWidth = 1, packedHeight = 1;
        readDictionary(reader, open, [&](std::string_view key, Tag const& value) {
            if (key == "aliases") {
                if (value.name != "array") invalid("frame aliases are not an array");
                readAliases(reader, value);
                return;
            }
            auto const field = [&](unsigned bit, auto&& parse) {
                if (parse(reader.text(value, m_scratch))) seen |= bit;
            };
            auto const pair = [&](unsigned bit, float& first, float& second) {
                field(bit, [&](std::string_view text) {
                    float values[2];
                    if (!parseTuple(text, kPairShape, values)) return false;
                    first = values[0]; second = values[1];
                    return true;
                });
            };
            auto const number = [&](unsigned bit, float& target) {
                field(bit, [&](std::string_view text) { return parseNumber(text, target); });
            };
            auto const flag = [&] {
                if (!parseFlag(value.name, reader.text(value, m_scratch), geometry.rotated)) seen |= kBadFlag;
            };
            if (m_format == 3) {
                if (key == "textureRect") field(1, [&](std::string_view text) {
                    float values[4];
                    if (!parseTuple(text, kRectShape, values)) return false;
                    geometry.x = values[0]; geometry.y = values[1];
                    packedWidth = values[2]; packedHeight = values[3];
                    return true;
                });
                else if (key == "spriteSize") pair(2, geometry.width, geometry.height);
                else if (key == "spriteOffset") pair(4, geometry.offsetX, geometry.offsetY);
                else if (key == "spriteSourceSize") pair(8, geometry.sourceWidth, geometry.sourceHeight);
                else if (key == "textureRotated") flag();
                else reader.skip(value);
            } else if (m_format != 0) {
                if (key == "frame") field(1 | 2, [&](std::string_view text) {
                    float values[4];
                    if (!parseTuple(text, kRectShape, values)) return false;
                    geometry.x = values[0]; geometry.y = values[1];
                    geometry.width = values[2]; geometry.height = values[3];
                    return true;
                });
                else if (key == "offset") pair(4, geometry.offsetX, geometry.offsetY);
                else if (key == "sourceSize") pair(8, geometry.sourceWidth, geometry.sourceHeight);
                else if (key == "rotated" && m_format == 2) flag();
                else reader.skip(value);
            } else {
                if (key == "x") number(1, geometry.x);
                else if (key == "y") number(2, geometry.y);
                else if (key == "width") number(4, geometry.width);
                else if (key == "height") number(8, geometry.height);
                else if (key == "offsetX") number(16, geometry.offsetX);
                else if (key == "offsetY") number(32, geometry.offsetY);
                else if (key == "originalWidth") number(0, originalWidth);
                else if (key == "originalHeight") number(0, originalHeight);
                else reader.skip(value);
            }
        });
        if (m_format == 0) {
            // Cocos accepts legacy files without original dimensions.
            geometry.sourceWidth = std::fabs(originalWidth);
            geometry.sourceHeight = std::fabs(originalHeight);
            if (geometry.sourceWidth <= 0 || geometry.sourceHeight <= 0) {
                geometry.sourceWidth = geometry.width;
                geometry.sourceHeight = geometry.height;
            }
        }
        unsigned const required = m_format == 0 ? 63 : 15;
        // Trimming a fully transparent sprite leaves an empty frame, which is valid.
        if (seen != required || geometry.x < 0 || geometry.y < 0 || geometry.width < 0 || geometry.height < 0
            || geometry.sourceWidth < 0 || geometry.sourceHeight < 0 || packedWidth < 0 || packedHeight < 0) {
            if (!m_frameError) m_frameError = ParseError{ParseStatus::Invalid, "atlas frame '"
                + std::string(m_document->name(frame)) + "' has missing or invalid geometry"};
            return;
        }
        if (geometry.width == 0 || geometry.height == 0) return;
        auto& document = *m_document;
        document.m_requiredWidth = std::max(document.m_requiredWidth,
            geometry.x + (geometry.rotated ? geometry.height : geometry.width));
        document.m_requiredHeight = std::max(document.m_requiredHeight,
            geometry.y + (geometry.rotated ? geometry.width : geometry.height));
    }

    void readAliases(XmlReader& reader, Tag const& open) {
        if (open.empty) return;
        auto const frame = static_cast<std::uint32_t>(m_document->m_frames.size());
        for (;;) {
            auto const tag = reader.tag();
            if (tag.closing) {
                if (tag.name != open.name) malformed();
                return;
            }
            auto const name = reader.text(tag, m_scratch);
            if (name.empty()) continue;
            AtlasDocument::Alias alias;
            store(name, alias.nameOffset, alias.nameLength);
            alias.frame = frame;
            m_document->m_aliases.push_back(alias);
        }
    }

    void store(std::string_view name, std::uint32_t& offset, std::uint32_t& length) {
        offset = static_cast<std::uint32_t>(m_document->m_names.size());
        length = static_cast<std::uint32_t>(name.size());
        m_document->m_names.append(name);
    }

    void finish() {
        auto& document = *m_document;
        if (document.m_textureName.empty()) document.m_textureName = std::move(m_realTextureName);

        // Like Cocos, let the last definition of a repeated name win.
        auto const count = document.m_frames.size();
        std::vector<std::uint32_t> moved(count);
        std::vector<AtlasDocument::Frame> unique;
        unique.reserve(count);
        std::size_t capacity = 16;
        while (capacity < count * 2) capacity *= 2;
        document.m_index.assign(capacity, 0);
        for (std::size_t i = 0; i < count; ++i) {
            auto const& frame = document.m_frames[i];
            auto const name = document.name(frame);
            auto slot = hashName(name) & (capacity - 1);
            while (auto const used = document.m_index[slot]) {
                if (document.name(unique[used - 1]) == name) break;
                slot = (slot + 1) & (capacity - 1);
            }
            if (auto const used = document.m_index[slot]) {
                unique[used - 1] = frame;
                moved[i] = used - 1;
            } else {
                moved[i] = static_cast<std::uint32_t>(unique.size());
                unique.push_back(frame);
                document.m_index[slot] = moved[i] + 1;
            }
        }
        document.m_frames = std::move(unique);

        // A frame always takes precedence over an alias with the same name.
        auto& aliases = document.m_aliases;
        std::erase_if(aliases, [&](AtlasDocument::Alias const& alias) {
            return document.find(document.name(alias)) != nullptr;
        });
        for (auto& alias : aliases) alias.frame = moved[alias.frame];
    }

    static constexpr unsigned kBadFlag = 1u << 31;

    std::shared_ptr<AtlasDocument> m_document;
    std::string m_scratch, m_realTextureName;
    std::optional<ParseError> m_frameError;
    int m_format = 0, m_declaredFormat = 0;
    bool m_hasFrames = false;
};

AtlasDocument::Frame const* AtlasDocument::find(std::string_view wanted) const {
    if (m_index.empty()) return nullptr;
    auto const mask = m_index.size() - 1;
    for (auto slot = hashName(wanted) & mask;; slot = (slot + 1) & mask) {
        auto const used = m_index[slot];
        if (!used) return nullptr;
        if (name(m_frames[used - 1]) == wanted) return &m_frames[used - 1];
    }
}

ParsedAtlas parseAtlas(std::string_view bytes) {
    return AtlasParser().parse(bytes);
}

AtlasChanges compareAtlases(AtlasDocument const& before, AtlasDocument const& after) {
    AtlasChanges changes;
    auto const& old = before.frames();
    auto const& now = after.frames();
    // Editors keep the frame order, so the frame at the same position is
    // almost always the one to compare with.
    auto const counterpart = [](AtlasDocument const& from, std::uint32_t index, AtlasDocument const& in) {
        auto const name = from.name(from.frames()[index]);
        if (index < in.frames().size() && in.name(in.frames()[index]) == name) return &in.frames()[index];
        return in.find(name);
    };
    for (std::uint32_t i = 0; i < now.size(); ++i) {
        auto const previous = counterpart(after, i, before);
        if (!previous || previous->geometry != now[i].geometry) changes.changed.push_back(i);
    }
    for (std::uint32_t i = 0; i < old.size(); ++i)
        if (!counterpart(before, i, after)) changes.removed.push_back(i);

    changes.aliases = !std::ranges::equal(before.aliases(), after.aliases(),
        [&](AtlasDocument::Alias const& a, AtlasDocument::Alias const& b) {
            return before.name(a) == after.name(b)
                && before.name(old[a.frame]) == after.name(now[b.frame]);
        });
    return changes;
}

}
