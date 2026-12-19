#include <Common/ZooKeeper/QuasarWire.h>
#include <Common/Crypto/PurePQTLS.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstring>

namespace Coordination
{

namespace
{

inline void putLE16(uint8_t * p, uint16_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

inline void putLE32(uint8_t * p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

inline uint16_t getLE16(const uint8_t * p)
{
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t getLE32(const uint8_t * p)
{
    return static_cast<uint32_t>(p[0])
        | (static_cast<uint32_t>(p[1]) << 8)
        | (static_cast<uint32_t>(p[2]) << 16)
        | (static_cast<uint32_t>(p[3]) << 24);
}

inline void appendBE32(std::vector<uint8_t> & dst, uint32_t v)
{
    dst.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    dst.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    dst.push_back(static_cast<uint8_t>(v & 0xFFu));
}

inline void appendBE64(std::vector<uint8_t> & dst, uint64_t v)
{
    appendBE32(dst, static_cast<uint32_t>(v >> 32));
    appendBE32(dst, static_cast<uint32_t>(v & 0xFFFFFFFFu));
}

inline void appendBool(std::vector<uint8_t> & dst, bool v)
{
    dst.push_back(v ? 1u : 0u);
}

inline void appendBytesBE(std::vector<uint8_t> & dst, std::span<const uint8_t> b)
{
    appendBE32(dst, static_cast<uint32_t>(b.size()));
    dst.insert(dst.end(), b.begin(), b.end());
}

inline void appendStringBE(std::vector<uint8_t> & dst, std::string_view s)
{
    appendBE32(dst, static_cast<uint32_t>(s.size()));
    dst.insert(dst.end(), s.begin(), s.end());
}

struct BinReaderBE
{
    std::span<const uint8_t> buf;
    size_t pos = 0;

    bool readU8(uint8_t & out)
    {
        if (pos + 1 > buf.size())
            return false;
        out = buf[pos++];
        return true;
    }

    bool readBool(bool & out)
    {
        uint8_t v = 0;
        if (!readU8(v))
            return false;
        out = (v != 0);
        return true;
    }

    bool readU32(uint32_t & out)
    {
        if (pos + 4 > buf.size())
            return false;
        out = (static_cast<uint32_t>(buf[pos]) << 24)
            | (static_cast<uint32_t>(buf[pos + 1]) << 16)
            | (static_cast<uint32_t>(buf[pos + 2]) << 8)
            | static_cast<uint32_t>(buf[pos + 3]);
        pos += 4;
        return true;
    }

    bool readU64(uint64_t & out)
    {
        uint32_t hi = 0;
        uint32_t lo = 0;
        if (!readU32(hi) || !readU32(lo))
            return false;
        out = (static_cast<uint64_t>(hi) << 32) | static_cast<uint64_t>(lo);
        return true;
    }

    bool readHash32(Hash32 & out)
    {
        if (pos + 32 > buf.size())
            return false;
        std::memcpy(out.data(), buf.data() + pos, 32);
        pos += 32;
        return true;
    }

    bool readBytes(std::vector<uint8_t> & out)
    {
        uint32_t n = 0;
        if (!readU32(n))
            return false;
        if (n > ZAP_MAX_FRAME_SIZE || pos + n > buf.size())
            return false;
        out.assign(buf.begin() + static_cast<ptrdiff_t>(pos), buf.begin() + static_cast<ptrdiff_t>(pos + n));
        pos += n;
        return true;
    }

    bool readString(String & out)
    {
        uint32_t n = 0;
        if (!readU32(n))
            return false;
        if (n > ZAP_MAX_FRAME_SIZE || pos + n > buf.size())
            return false;
        out.assign(reinterpret_cast<const char *>(buf.data() + pos), n);
        pos += n;
        return true;
    }
};

bool readQuasarCertFrom(BinReaderBE & r, QuasarCert & c)
{
    if (!r.readU32(c.chain_id)
        || !r.readU64(c.epoch)
        || !r.readU64(c.height)
        || !r.readHash32(c.prev_hash)
        || !r.readHash32(c.value_hash)
        || !r.readBytes(c.finality_digest)
        || !r.readBytes(c.aggregate_bls))
        return false;

    uint32_t n = 0;
    if (!r.readU32(n) || n > 1024)
        return false;
    c.mldsa_sigs.clear();
    for (uint32_t i = 0; i < n; ++i)
    {
        String id;
        std::vector<uint8_t> sig;
        if (!r.readString(id) || !r.readBytes(sig))
            return false;
        c.mldsa_sigs.emplace(std::move(id), std::move(sig));
    }
    return true;
}

// --- Minimal allocation-light JSON builder & recursive-descent parser ---

void appendJsonEscapedString(String & out, std::string_view s)
{
    out.push_back('"');
    for (unsigned char ch : s)
    {
        switch (ch)
        {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (ch < 0x20)
                {
                    static constexpr char hex[] = "0123456789abcdef";
                    out += "\\u00";
                    out.push_back(hex[(ch >> 4) & 0xF]);
                    out.push_back(hex[ch & 0xF]);
                }
                else
                {
                    out.push_back(static_cast<char>(ch));
                }
                break;
        }
    }
    out.push_back('"');
}

void appendStatJson(String & out, const Stat & st)
{
    out += "{\"czxid\":";
    out += std::to_string(st.czxid);
    out += ",\"mzxid\":";
    out += std::to_string(st.mzxid);
    out += ",\"ctime\":";
    out += std::to_string(st.ctime);
    out += ",\"mtime\":";
    out += std::to_string(st.mtime);
    out += ",\"version\":";
    out += std::to_string(st.version);
    out += ",\"cversion\":";
    out += std::to_string(st.cversion);
    out += ",\"aversion\":";
    out += std::to_string(st.aversion);
    out += ",\"ephemeral_owner\":";
    out += std::to_string(st.ephemeralOwner);
    out += ",\"data_length\":";
    out += std::to_string(st.dataLength);
    out += ",\"num_children\":";
    out += std::to_string(st.numChildren);
    out += ",\"pzxid\":";
    out += std::to_string(st.pzxid);
    out.push_back('}');
}

void appendRequestJson(String & out, const QuasarKeeperReq & req)
{
    out += "{\"op\":";
    out += std::to_string(static_cast<int32_t>(req.op));
    if (req.xid != 0)
    {
        out += ",\"xid\":";
        out += std::to_string(req.xid);
    }
    if (!req.path.empty())
    {
        out += ",\"path\":";
        appendJsonEscapedString(out, req.path);
    }
    if (!req.data.empty())
    {
        out += ",\"data\":";
        appendJsonEscapedString(
            out,
            base64Encode(std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(req.data.data()), req.data.size())));
    }
    if (!req.acls.empty())
    {
        out += ",\"acls\":[";
        for (size_t i = 0; i < req.acls.size(); ++i)
        {
            if (i > 0)
                out.push_back(',');
            out += "{\"permissions\":";
            out += std::to_string(req.acls[i].permissions);
            out += ",\"scheme\":";
            appendJsonEscapedString(out, req.acls[i].scheme);
            out += ",\"id\":";
            appendJsonEscapedString(out, req.acls[i].id);
            out.push_back('}');
        }
        out.push_back(']');
    }
    if (req.flags != 0)
    {
        out += ",\"flags\":";
        out += std::to_string(req.flags);
    }
    if (req.version != 0)
    {
        out += ",\"version\":";
        out += std::to_string(req.version);
    }
    if (req.watch)
        out += ",\"watch\":true";
    if (req.list_filter != 0)
    {
        out += ",\"list_filter\":";
        out += std::to_string(static_cast<uint32_t>(req.list_filter));
    }
    if (req.with_stat)
        out += ",\"with_stat\":true";
    if (req.with_data)
        out += ",\"with_data\":true";
    if (req.remove_limit != 0)
    {
        out += ",\"remove_limit\":";
        out += std::to_string(req.remove_limit);
    }
    if (req.stat_to_check)
    {
        out += ",\"stat_to_check\":";
        appendStatJson(out, *req.stat_to_check);
    }
    if (!req.sub_requests.empty())
    {
        out += ",\"sub_requests\":[";
        for (size_t i = 0; i < req.sub_requests.size(); ++i)
        {
            if (i > 0)
                out.push_back(',');
            appendRequestJson(out, req.sub_requests[i]);
        }
        out.push_back(']');
    }
    out.push_back('}');
}

void appendResponseJson(String & out, const QuasarKeeperResp & resp)
{
    out += "{\"XID\":";
    out += std::to_string(resp.xid);
    out += ",\"Zxid\":";
    out += std::to_string(resp.zxid);
    out += ",\"Err\":";
    out += std::to_string(static_cast<int32_t>(resp.err));
    out += ",\"Op\":";
    out += std::to_string(static_cast<int32_t>(resp.op));
    out += ",\"PathCreated\":";
    appendJsonEscapedString(out, resp.path_created);
    if (!resp.data.empty())
    {
        out += ",\"Data\":";
        appendJsonEscapedString(
            out,
            base64Encode(std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(resp.data.data()), resp.data.size())));
    }
    else
    {
        out += ",\"Data\":null";
    }
    out += ",\"Stat\":";
    appendStatJson(out, resp.stat);
    out += ",\"Children\":[";
    for (size_t i = 0; i < resp.children.size(); ++i)
    {
        if (i > 0)
            out.push_back(',');
        appendJsonEscapedString(out, resp.children[i]);
    }
    out += "],\"ChildStats\":[";
    for (size_t i = 0; i < resp.child_stats.size(); ++i)
    {
        if (i > 0)
            out.push_back(',');
        appendStatJson(out, resp.child_stats[i]);
    }
    out += "],\"ChildData\":[";
    for (size_t i = 0; i < resp.child_data.size(); ++i)
    {
        if (i > 0)
            out.push_back(',');
        appendJsonEscapedString(
            out,
            base64Encode(std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(resp.child_data[i].data()), resp.child_data[i].size())));
    }
    out += "],\"ACLs\":[";
    for (size_t i = 0; i < resp.acls.size(); ++i)
    {
        if (i > 0)
            out.push_back(',');
        out += "{\"permissions\":";
        out += std::to_string(resp.acls[i].permissions);
        out += ",\"scheme\":";
        appendJsonEscapedString(out, resp.acls[i].scheme);
        out += ",\"id\":";
        appendJsonEscapedString(out, resp.acls[i].id);
        out.push_back('}');
    }
    out += "],\"SyncPath\":";
    appendJsonEscapedString(out, resp.sync_path);
    out += ",\"SubResps\":[";
    for (size_t i = 0; i < resp.sub_resps.size(); ++i)
    {
        if (i > 0)
            out.push_back(',');
        appendResponseJson(out, resp.sub_resps[i]);
    }
    out += "],\"MultiFailed\":";
    out += resp.multi_failed ? "true}" : "false}";
}

struct JsonParser
{
    std::string_view s;
    size_t pos = 0;

    void skipWs()
    {
        while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos])))
            ++pos;
    }

    bool consume(char c)
    {
        skipWs();
        if (pos < s.size() && s[pos] == c)
        {
            ++pos;
            return true;
        }
        return false;
    }

    bool consumeNull()
    {
        skipWs();
        if (s.substr(pos, 4) == "null")
        {
            pos += 4;
            return true;
        }
        return false;
    }

    bool parseBool(bool & out)
    {
        skipWs();
        if (s.substr(pos, 4) == "true")
        {
            pos += 4;
            out = true;
            return true;
        }
        if (s.substr(pos, 5) == "false")
        {
            pos += 5;
            out = false;
            return true;
        }
        return false;
    }

    bool parseInt64(int64_t & out)
    {
        skipWs();
        size_t start = pos;
        if (pos < s.size() && (s[pos] == '-' || s[pos] == '+'))
            ++pos;
        size_t digits = pos;
        while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos])))
            ++pos;
        if (pos == digits)
            return false;
        auto res = std::from_chars(s.data() + start, s.data() + pos, out);
        return res.ec == std::errc{};
    }

    bool parseString(String & out)
    {
        skipWs();
        if (pos >= s.size() || s[pos] != '"')
            return false;
        ++pos;
        out.clear();
        while (pos < s.size())
        {
            char c = s[pos++];
            if (c == '"')
                return true;
            if (c == '\\')
            {
                if (pos >= s.size())
                    return false;
                char esc = s[pos++];
                switch (esc)
                {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u':
                    {
                        if (pos + 4 > s.size())
                            return false;
                        uint32_t cp = 0;
                        auto res = std::from_chars(s.data() + pos, s.data() + pos + 4, cp, 16);
                        if (res.ec != std::errc{})
                            return false;
                        pos += 4;
                        if (cp < 0x80)
                        {
                            out.push_back(static_cast<char>(cp));
                        }
                        else if (cp < 0x800)
                        {
                            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        }
                        else
                        {
                            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        }
                        break;
                    }
                    default:
                        return false;
                }
            }
            else
            {
                out.push_back(c);
            }
        }
        return false;
    }

    bool skipValue(int depth = 0)
    {
        if (depth > 64)
            return false;
        skipWs();
        if (pos >= s.size())
            return false;
        char c = s[pos];
        if (c == '"')
        {
            String tmp;
            return parseString(tmp);
        }
        if (c == '{')
        {
            ++pos;
            if (consume('}'))
                return true;
            while (true)
            {
                String k;
                if (!parseString(k) || !consume(':') || !skipValue(depth + 1))
                    return false;
                if (consume(','))
                    continue;
                return consume('}');
            }
        }
        if (c == '[')
        {
            ++pos;
            if (consume(']'))
                return true;
            while (true)
            {
                if (!skipValue(depth + 1))
                    return false;
                if (consume(','))
                    continue;
                return consume(']');
            }
        }
        if (c == 't' || c == 'f')
        {
            bool b = false;
            return parseBool(b);
        }
        if (c == 'n')
            return consumeNull();
        size_t start = pos;
        while (pos < s.size() && (std::isdigit(static_cast<unsigned char>(s[pos])) || s[pos] == '-' || s[pos] == '+' || s[pos] == '.' || s[pos] == 'e' || s[pos] == 'E'))
            ++pos;
        return pos > start;
    }

    bool parseStat(Stat & st)
    {
        if (consumeNull())
            return true;
        if (!consume('{'))
            return false;
        if (consume('}'))
            return true;
        while (true)
        {
            String key;
            if (!parseString(key) || !consume(':'))
                return false;
            int64_t iv = 0;
            if (key == "czxid") { if (!parseInt64(iv)) return false; st.czxid = iv; }
            else if (key == "mzxid") { if (!parseInt64(iv)) return false; st.mzxid = iv; }
            else if (key == "ctime") { if (!parseInt64(iv)) return false; st.ctime = iv; }
            else if (key == "mtime") { if (!parseInt64(iv)) return false; st.mtime = iv; }
            else if (key == "version") { if (!parseInt64(iv)) return false; st.version = static_cast<int32_t>(iv); }
            else if (key == "cversion") { if (!parseInt64(iv)) return false; st.cversion = static_cast<int32_t>(iv); }
            else if (key == "aversion") { if (!parseInt64(iv)) return false; st.aversion = static_cast<int32_t>(iv); }
            else if (key == "ephemeral_owner") { if (!parseInt64(iv)) return false; st.ephemeralOwner = iv; }
            else if (key == "data_length") { if (!parseInt64(iv)) return false; st.dataLength = static_cast<int32_t>(iv); }
            else if (key == "num_children") { if (!parseInt64(iv)) return false; st.numChildren = static_cast<int32_t>(iv); }
            else if (key == "pzxid") { if (!parseInt64(iv)) return false; st.pzxid = iv; }
            else if (!skipValue()) return false;

            if (consume(','))
                continue;
            return consume('}');
        }
    }

    bool parseACL(ACL & acl)
    {
        if (!consume('{'))
            return false;
        if (consume('}'))
            return true;
        while (true)
        {
            String key;
            if (!parseString(key) || !consume(':'))
                return false;
            if (key == "permissions")
            {
                int64_t iv = 0;
                if (!parseInt64(iv)) return false;
                acl.permissions = static_cast<int32_t>(iv);
            }
            else if (key == "scheme")
            {
                if (!parseString(acl.scheme)) return false;
            }
            else if (key == "id")
            {
                if (!parseString(acl.id)) return false;
            }
            else if (!skipValue())
                return false;

            if (consume(','))
                continue;
            return consume('}');
        }
    }

    bool parseBase64StringField(String & out)
    {
        if (consumeNull())
        {
            out.clear();
            return true;
        }
        String b64;
        if (!parseString(b64))
            return false;
        auto decoded = base64Decode(b64);
        if (!decoded)
            return false;
        out.assign(reinterpret_cast<const char *>(decoded->data()), decoded->size());
        return true;
    }

    bool parseResponse(QuasarKeeperResp & resp, int depth = 0)
    {
        if (depth > 16)
            return false;
        if (!consume('{'))
            return false;
        if (consume('}'))
            return true;
        while (true)
        {
            String key;
            if (!parseString(key) || !consume(':'))
                return false;

            if (key == "XID" || key == "xid")
            {
                if (!parseInt64(resp.xid)) return false;
            }
            else if (key == "Zxid" || key == "zxid")
            {
                if (!parseInt64(resp.zxid)) return false;
            }
            else if (key == "Err" || key == "err")
            {
                int64_t iv = 0;
                if (!parseInt64(iv)) return false;
                resp.err = static_cast<Error>(static_cast<int32_t>(iv));
            }
            else if (key == "Op" || key == "op")
            {
                int64_t iv = 0;
                if (!parseInt64(iv)) return false;
                resp.op = static_cast<OpNum>(static_cast<int32_t>(iv));
            }
            else if (key == "PathCreated" || key == "path_created")
            {
                if (!consumeNull() && !parseString(resp.path_created)) return false;
            }
            else if (key == "Data" || key == "data")
            {
                if (!parseBase64StringField(resp.data)) return false;
            }
            else if (key == "Stat" || key == "stat")
            {
                if (!parseStat(resp.stat)) return false;
            }
            else if (key == "Children" || key == "children")
            {
                if (!consumeNull())
                {
                    if (!consume('[')) return false;
                    if (!consume(']'))
                    {
                        while (true)
                        {
                            String item;
                            if (!parseString(item)) return false;
                            resp.children.push_back(std::move(item));
                            if (consume(',')) continue;
                            if (!consume(']')) return false;
                            break;
                        }
                    }
                }
            }
            else if (key == "ChildStats" || key == "child_stats")
            {
                if (!consumeNull())
                {
                    if (!consume('[')) return false;
                    if (!consume(']'))
                    {
                        while (true)
                        {
                            Stat st{};
                            if (!parseStat(st)) return false;
                            resp.child_stats.push_back(st);
                            if (consume(',')) continue;
                            if (!consume(']')) return false;
                            break;
                        }
                    }
                }
            }
            else if (key == "ChildData" || key == "child_data")
            {
                if (!consumeNull())
                {
                    if (!consume('[')) return false;
                    if (!consume(']'))
                    {
                        while (true)
                        {
                            String item;
                            if (!parseBase64StringField(item)) return false;
                            resp.child_data.push_back(std::move(item));
                            if (consume(',')) continue;
                            if (!consume(']')) return false;
                            break;
                        }
                    }
                }
            }
            else if (key == "ACLs" || key == "acls")
            {
                if (!consumeNull())
                {
                    if (!consume('[')) return false;
                    if (!consume(']'))
                    {
                        while (true)
                        {
                            ACL acl{};
                            if (!parseACL(acl)) return false;
                            resp.acls.push_back(std::move(acl));
                            if (consume(',')) continue;
                            if (!consume(']')) return false;
                            break;
                        }
                    }
                }
            }
            else if (key == "SyncPath" || key == "sync_path")
            {
                if (!consumeNull() && !parseString(resp.sync_path)) return false;
            }
            else if (key == "SubResps" || key == "sub_resps")
            {
                if (!consumeNull())
                {
                    if (!consume('[')) return false;
                    if (!consume(']'))
                    {
                        while (true)
                        {
                            QuasarKeeperResp sub;
                            if (!parseResponse(sub, depth + 1)) return false;
                            resp.sub_resps.push_back(std::move(sub));
                            if (consume(',')) continue;
                            if (!consume(']')) return false;
                            break;
                        }
                    }
                }
            }
            else if (key == "MultiFailed" || key == "multi_failed")
            {
                if (!parseBool(resp.multi_failed)) return false;
            }
            else if (!skipValue())
            {
                return false;
            }

            if (consume(','))
                continue;
            return consume('}');
        }
    }

    bool parseRequestForTriggers(std::vector<std::pair<String, Event>> & triggers, int depth = 0)
    {
        if (depth > 8)
            return false;
        if (consumeNull())
            return true;
        if (!consume('{'))
            return false;
        if (consume('}'))
            return true;

        OpNum op = OpNum::Error;
        String path;
        std::vector<std::pair<String, Event>> sub_triggers;

        while (true)
        {
            String key;
            if (!parseString(key) || !consume(':'))
                return false;
            if (key == "op")
            {
                int64_t iv = 0;
                if (!parseInt64(iv)) return false;
                op = static_cast<OpNum>(static_cast<int32_t>(iv));
            }
            else if (key == "path")
            {
                if (!parseString(path)) return false;
            }
            else if (key == "sub_requests")
            {
                if (!consumeNull())
                {
                    if (!consume('[')) return false;
                    if (!consume(']'))
                    {
                        while (true)
                        {
                            if (!parseRequestForTriggers(sub_triggers, depth + 1)) return false;
                            if (consume(',')) continue;
                            if (!consume(']')) return false;
                            break;
                        }
                    }
                }
            }
            else if (!skipValue())
            {
                return false;
            }
            if (consume(','))
                continue;
            if (!consume('}'))
                return false;
            break;
        }

        if (!path.empty())
        {
            switch (op)
            {
                case OpNum::Create:
                case OpNum::Create2:
                case OpNum::CreateIfNotExists:
                case OpNum::CreateContainer:
                case OpNum::CreateTTL:
                    triggers.emplace_back(path, Event::CREATED);
                    break;
                case OpNum::Remove:
                case OpNum::TryRemove:
                case OpNum::RemoveRecursive:
                    triggers.emplace_back(path, Event::DELETED);
                    break;
                case OpNum::Set:
                case OpNum::SetACL:
                    triggers.emplace_back(path, Event::CHANGED);
                    break;
                default:
                    break;
            }
        }
        for (auto & t : sub_triggers)
            triggers.push_back(std::move(t));
        return true;
    }
};

} /// namespace

// --- lux.network/zap v1.2.14 binary framing ---

std::vector<uint8_t> encodeZAPNodeIDHandshake(std::string_view node_id)
{
    const size_t n = std::min(node_id.size(), ZAP_MAX_NODE_ID_LEN);
    std::vector<uint8_t> buf(ZAP_HEADER_SIZE + 64, 0);
    buf[0] = 'Z';
    buf[1] = 'A';
    buf[2] = 'P';
    buf[3] = 0;
    putLE16(buf.data() + 4, ZAP_WIRE_VERSION_2);
    putLE16(buf.data() + 6, 0);
    putLE32(buf.data() + 8, static_cast<uint32_t>(ZAP_HEADER_SIZE));
    putLE32(buf.data() + 12, static_cast<uint32_t>(buf.size()));
    if (n > 0)
        std::memcpy(buf.data() + ZAP_HEADER_SIZE, node_id.data(), n);
    putLE32(buf.data() + ZAP_HEADER_SIZE + ZAP_MAX_NODE_ID_LEN, static_cast<uint32_t>(n));
    return buf;
}

std::optional<String> decodeZAPNodeIDHandshake(std::span<const uint8_t> raw)
{
    if (raw.size() < ZAP_HEADER_SIZE + 64)
        return std::nullopt;
    if (raw[0] != 'Z' || raw[1] != 'A' || raw[2] != 'P' || raw[3] != 0)
        return std::nullopt;
    uint16_t ver = getLE16(raw.data() + 4);
    if (ver != 1 && ver != ZAP_WIRE_VERSION_2)
        return std::nullopt;
    uint32_t root_off = getLE32(raw.data() + 8);
    uint32_t total_sz = getLE32(raw.data() + 12);
    if (total_sz < ZAP_HEADER_SIZE || total_sz > raw.size() || root_off + 64 > total_sz)
        return std::nullopt;
    uint32_t id_len = getLE32(raw.data() + root_off + ZAP_MAX_NODE_ID_LEN);
    if (id_len == 0 || id_len > ZAP_MAX_NODE_ID_LEN)
        return std::nullopt;
    return String(reinterpret_cast<const char *>(raw.data() + root_off), id_len);
}

std::vector<uint8_t> encodeZAPRaw(uint16_t op, std::span<const uint8_t> payload)
{
    const size_t total = ZAP_HEADER_SIZE + 8 + payload.size();
    std::vector<uint8_t> buf(total, 0);
    buf[0] = 'Z';
    buf[1] = 'A';
    buf[2] = 'P';
    buf[3] = 0;
    putLE16(buf.data() + 4, ZAP_WIRE_VERSION_2);
    putLE16(buf.data() + 6, static_cast<uint16_t>(op << 8));
    putLE32(buf.data() + 8, static_cast<uint32_t>(ZAP_HEADER_SIZE));
    putLE32(buf.data() + 12, static_cast<uint32_t>(total));

    if (!payload.empty())
    {
        /// Root object starts at offset 16 (fixed size 8 bytes). Tail starts at offset 24 -> relOffset = 8.
        putLE32(buf.data() + ZAP_HEADER_SIZE, 8u);
        putLE32(buf.data() + ZAP_HEADER_SIZE + 4, static_cast<uint32_t>(payload.size()));
        std::memcpy(buf.data() + ZAP_HEADER_SIZE + 8, payload.data(), payload.size());
    }
    return buf;
}

bool decodeZAPRaw(std::span<const uint8_t> raw, uint16_t & op_out, std::vector<uint8_t> & payload_out)
{
    if (raw.size() < ZAP_HEADER_SIZE + 8)
        return false;
    if (raw[0] != 'Z' || raw[1] != 'A' || raw[2] != 'P' || raw[3] != 0)
        return false;
    uint16_t ver = getLE16(raw.data() + 4);
    if (ver != 1 && ver != ZAP_WIRE_VERSION_2)
        return false;
    uint16_t flags = getLE16(raw.data() + 6);
    uint32_t root_off = getLE32(raw.data() + 8);
    uint32_t total_sz = getLE32(raw.data() + 12);
    if (total_sz < ZAP_HEADER_SIZE + 8 || total_sz > raw.size() || root_off + 8 > total_sz)
        return false;

    op_out = static_cast<uint16_t>(flags >> 8);
    int32_t rel_off = static_cast<int32_t>(getLE32(raw.data() + root_off));
    uint32_t len = getLE32(raw.data() + root_off + 4);
    if (len == 0)
    {
        payload_out.clear();
        return true;
    }
    int64_t data_pos = static_cast<int64_t>(root_off) + static_cast<int64_t>(rel_off);
    if (data_pos < static_cast<int64_t>(ZAP_HEADER_SIZE) || static_cast<uint64_t>(data_pos) + len > total_sz)
        return false;

    payload_out.assign(
        raw.begin() + static_cast<ptrdiff_t>(data_pos),
        raw.begin() + static_cast<ptrdiff_t>(data_pos + len));
    return true;
}

std::vector<uint8_t> wrapZAPCorrelated(uint32_t corr_id, uint32_t flag, std::span<const uint8_t> zap_msg)
{
    std::vector<uint8_t> out(ZAP_CORRELATED_HDR_SIZE + zap_msg.size());
    putLE32(out.data(), corr_id);
    putLE32(out.data() + 4, flag);
    if (!zap_msg.empty())
        std::memcpy(out.data() + ZAP_CORRELATED_HDR_SIZE, zap_msg.data(), zap_msg.size());
    return out;
}

bool unwrapZAPCorrelated(
    std::span<const uint8_t> frame,
    uint32_t & corr_id_out,
    uint32_t & flag_out,
    std::span<const uint8_t> & zap_msg_out)
{
    if (frame.size() < ZAP_CORRELATED_HDR_SIZE + ZAP_HEADER_SIZE)
        return false;
    uint32_t flag = getLE32(frame.data() + 4);
    if (flag != ZAP_REQ_FLAG_REQ && flag != ZAP_REQ_FLAG_RESP)
        return false;
    /// Verify inner ZAP magic to distinguish correlated Call envelopes from uncorrelated Send frames.
    if (frame[8] != 'Z' || frame[9] != 'A' || frame[10] != 'P' || frame[11] != 0)
        return false;
    corr_id_out = getLE32(frame.data());
    flag_out = flag;
    zap_msg_out = frame.subspan(ZAP_CORRELATED_HDR_SIZE);
    return true;
}

// --- Quasar client/server binary RPC codecs ---

void appendQuasarCert(std::vector<uint8_t> & dst, const QuasarCert & cert)
{
    appendBE32(dst, cert.chain_id);
    appendBE64(dst, cert.epoch);
    appendBE64(dst, cert.height);
    dst.insert(dst.end(), cert.prev_hash.begin(), cert.prev_hash.end());
    dst.insert(dst.end(), cert.value_hash.begin(), cert.value_hash.end());
    appendBytesBE(dst, cert.finality_digest);
    appendBytesBE(dst, cert.aggregate_bls);
    appendBE32(dst, static_cast<uint32_t>(cert.mldsa_sigs.size()));
    /// std::map iterates keys in ascending lexicographical order, matching Go's sort.Strings(ids).
    for (const auto & [id, sig] : cert.mldsa_sigs)
    {
        appendStringBE(dst, id);
        appendBytesBE(dst, sig);
    }
}

std::optional<QuasarCert> decodeQuasarCert(std::span<const uint8_t> raw)
{
    BinReaderBE r{raw, 0};
    QuasarCert cert;
    if (!readQuasarCertFrom(r, cert))
        return std::nullopt;
    return cert;
}

std::vector<uint8_t> encodeQuasarApplyReq(
    uint64_t req_id,
    bool include_cert,
    const std::vector<std::vector<uint8_t>> & payloads)
{
    size_t total = 16;
    for (const auto & p : payloads)
        total += 4 + p.size();
    std::vector<uint8_t> dst;
    dst.reserve(total);
    appendBE64(dst, req_id);
    appendBool(dst, include_cert);
    appendBE32(dst, static_cast<uint32_t>(payloads.size()));
    for (const auto & p : payloads)
        appendBytesBE(dst, p);
    return dst;
}

bool decodeQuasarApplyReq(
    std::span<const uint8_t> raw,
    uint64_t & req_id_out,
    bool & include_cert_out,
    std::vector<std::vector<uint8_t>> & payloads_out)
{
    BinReaderBE r{raw, 0};
    uint32_t n = 0;
    if (!r.readU64(req_id_out) || !r.readBool(include_cert_out) || !r.readU32(n) || n > 65536)
        return false;
    payloads_out.clear();
    payloads_out.reserve(n);
    for (uint32_t i = 0; i < n; ++i)
    {
        std::vector<uint8_t> item;
        if (!r.readBytes(item))
            return false;
        payloads_out.push_back(std::move(item));
    }
    return true;
}

std::vector<uint8_t> encodeQuasarApplyResp(const QuasarApplyResponse & resp)
{
    std::vector<uint8_t> dst;
    dst.reserve(128);
    appendBE64(dst, resp.req_id);
    appendBool(dst, resp.ok);
    appendStringBE(dst, resp.err);
    appendBE64(dst, resp.epoch);
    appendBE64(dst, resp.height);
    dst.insert(dst.end(), resp.state_hash.begin(), resp.state_hash.end());
    appendBE32(dst, static_cast<uint32_t>(resp.results.size()));
    for (const auto & res : resp.results)
    {
        appendBytesBE(dst, res.data);
        appendStringBE(dst, res.err);
    }
    appendBool(dst, resp.cert.has_value());
    if (resp.cert)
        appendQuasarCert(dst, *resp.cert);
    return dst;
}

std::optional<QuasarApplyResponse> decodeQuasarApplyResp(std::span<const uint8_t> raw)
{
    BinReaderBE r{raw, 0};
    QuasarApplyResponse resp;
    if (!r.readU64(resp.req_id)
        || !r.readBool(resp.ok)
        || !r.readString(resp.err)
        || !r.readU64(resp.epoch)
        || !r.readU64(resp.height)
        || !r.readHash32(resp.state_hash))
        return std::nullopt;

    uint32_t rn = 0;
    if (!r.readU32(rn) || rn > 65536)
        return std::nullopt;
    resp.results.resize(rn);
    for (uint32_t i = 0; i < rn; ++i)
    {
        if (!r.readBytes(resp.results[i].data) || !r.readString(resp.results[i].err))
            return std::nullopt;
    }

    bool has_cert = false;
    if (!r.readBool(has_cert))
        return std::nullopt;
    if (has_cert)
    {
        QuasarCert c;
        if (!readQuasarCertFrom(r, c))
            return std::nullopt;
        resp.cert = std::move(c);
    }
    return resp;
}

std::vector<uint8_t> encodeQuasarReadResp(const QuasarReadResponse & resp)
{
    std::vector<uint8_t> dst;
    dst.reserve(64 + resp.data.size());
    appendBool(dst, resp.ok);
    appendStringBE(dst, resp.err);
    appendBE64(dst, resp.epoch);
    appendBE64(dst, resp.height);
    dst.insert(dst.end(), resp.state_hash.begin(), resp.state_hash.end());
    appendBytesBE(dst, resp.data);
    return dst;
}

std::optional<QuasarReadResponse> decodeQuasarReadResp(std::span<const uint8_t> raw)
{
    BinReaderBE r{raw, 0};
    QuasarReadResponse resp;
    if (!r.readBool(resp.ok)
        || !r.readString(resp.err)
        || !r.readU64(resp.epoch)
        || !r.readU64(resp.height)
        || !r.readHash32(resp.state_hash)
        || !r.readBytes(resp.data))
        return std::nullopt;
    return resp;
}

std::vector<uint8_t> encodeQuasarFinalizedAck(const QuasarFinalizedAck & ack)
{
    std::vector<uint8_t> dst;
    dst.reserve(24 + ack.err.size());
    appendBool(dst, ack.ok);
    appendBE64(dst, ack.height);
    appendStringBE(dst, ack.err);
    return dst;
}

std::optional<QuasarFinalizedAck> decodeQuasarFinalizedAck(std::span<const uint8_t> raw)
{
    BinReaderBE r{raw, 0};
    QuasarFinalizedAck ack;
    if (!r.readBool(ack.ok) || !r.readU64(ack.height) || !r.readString(ack.err))
        return std::nullopt;
    return ack;
}

std::vector<uint8_t> encodeQuasarWatchEvent(const QuasarWatchEvent & ev)
{
    std::vector<uint8_t> dst;
    dst.reserve(56 + ev.payload.size());
    appendBE64(dst, ev.epoch);
    appendBE64(dst, ev.height);
    dst.insert(dst.end(), ev.state_hash.begin(), ev.state_hash.end());
    appendBytesBE(dst, ev.payload);
    return dst;
}

std::optional<QuasarWatchEvent> decodeQuasarWatchEvent(std::span<const uint8_t> raw)
{
    BinReaderBE r{raw, 0};
    QuasarWatchEvent ev;
    if (!r.readU64(ev.epoch)
        || !r.readU64(ev.height)
        || !r.readHash32(ev.state_hash)
        || !r.readBytes(ev.payload))
        return std::nullopt;
    return ev;
}

bool verifyQuasarCert(
    const QuasarCert & cert,
    uint64_t expected_epoch,
    uint64_t expected_height,
    uint32_t quorum_threshold,
    const std::map<String, std::vector<uint8_t>> & validator_mldsa_pubkeys,
    String & error_out)
{
    if (cert.epoch != expected_epoch)
    {
        error_out = "QuasarCert epoch mismatch";
        return false;
    }
    if (cert.height != expected_height)
    {
        error_out = "QuasarCert height mismatch";
        return false;
    }
    if (cert.finality_digest.empty())
    {
        error_out = "QuasarCert missing finality_digest";
        return false;
    }
    const uint32_t required = std::max<uint32_t>(1, quorum_threshold);
    if (cert.mldsa_sigs.size() < required)
    {
        error_out = "QuasarCert insufficient ML-DSA-65 signer count";
        return false;
    }

    if (!validator_mldsa_pubkeys.empty())
    {
#if USE_SSL
        uint32_t verified_count = 0;
        for (const auto & [validator_id, sig] : cert.mldsa_sigs)
        {
            auto it = validator_mldsa_pubkeys.find(validator_id);
            if (it == validator_mldsa_pubkeys.end())
            {
                error_out = "QuasarCert contains signature from unknown validator: " + validator_id;
                return false;
            }
            if (!DB::verifyMLDSA65Signature(it->second, cert.finality_digest, sig, DB::QUASAR_FIPS_MLDSA_CONTEXT))
            {
                error_out = "QuasarCert FIPS 204 ML-DSA-65 signature verification failed for validator: " + validator_id;
                return false;
            }
            ++verified_count;
        }
        if (verified_count < required)
        {
            error_out = "QuasarCert verified ML-DSA-65 signatures below quorum threshold";
            return false;
        }
#else
        error_out = "QuasarCert ML-DSA-65 verification unavailable (USE_SSL=0)";
        return false;
#endif
    }
    return true;
}

// --- quasarkeeper JSON + Base64 helpers ---

String base64Encode(std::span<const uint8_t> input)
{
    static constexpr char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    String out;
    out.reserve(((input.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= input.size())
    {
        uint32_t v = (static_cast<uint32_t>(input[i]) << 16)
            | (static_cast<uint32_t>(input[i + 1]) << 8)
            | static_cast<uint32_t>(input[i + 2]);
        out.push_back(tbl[(v >> 18) & 0x3F]);
        out.push_back(tbl[(v >> 12) & 0x3F]);
        out.push_back(tbl[(v >> 6) & 0x3F]);
        out.push_back(tbl[v & 0x3F]);
        i += 3;
    }
    if (i < input.size())
    {
        uint32_t v = static_cast<uint32_t>(input[i]) << 16;
        if (i + 1 < input.size())
            v |= static_cast<uint32_t>(input[i + 1]) << 8;
        out.push_back(tbl[(v >> 18) & 0x3F]);
        out.push_back(tbl[(v >> 12) & 0x3F]);
        out.push_back(i + 1 < input.size() ? tbl[(v >> 6) & 0x3F] : '=');
        out.push_back('=');
    }
    return out;
}

std::optional<std::vector<uint8_t>> base64Decode(std::string_view input)
{
    static constexpr auto decodeChar = [](unsigned char c) -> int
    {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };

    std::vector<uint8_t> out;
    out.reserve((input.size() * 3) / 4);
    int val = 0;
    int valb = -8;
    for (unsigned char c : input)
    {
        if (c == '=' || std::isspace(c))
            continue;
        int d = decodeChar(c);
        if (d < 0)
            return std::nullopt;
        val = (val << 6) + d;
        valb += 6;
        if (valb >= 0)
        {
            out.push_back(static_cast<uint8_t>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return out;
}

std::optional<std::vector<uint8_t>> hexDecode(std::string_view hex)
{
    if (hex.starts_with("0x") || hex.starts_with("0X"))
        hex.remove_prefix(2);
    if (hex.size() % 2 != 0)
        return std::nullopt;
    auto nibble = [](char c) -> int
    {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::vector<uint8_t> out;
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2)
    {
        int hi = nibble(hex[i]);
        int lo = nibble(hex[i + 1]);
        if (hi < 0 || lo < 0)
            return std::nullopt;
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return out;
}

std::vector<uint8_t> encodeQuasarSessionCreateMutation(
    int64_t session_id,
    int32_t timeout_ms,
    const std::array<uint8_t, PASSWORD_LENGTH> & password)
{
    String out;
    out.reserve(160);
    out += "{\"kind\":";
    out += std::to_string(static_cast<uint8_t>(QuasarMutationKind::SessionCreate));
    out += ",\"session_id\":";
    out += std::to_string(session_id);
    out += ",\"timeout_ms\":";
    out += std::to_string(timeout_ms);
    out += ",\"password\":[";
    for (size_t i = 0; i < PASSWORD_LENGTH; ++i)
    {
        if (i > 0)
            out.push_back(',');
        out += std::to_string(static_cast<uint32_t>(password[i]));
    }
    out += "]}";
    return std::vector<uint8_t>(out.begin(), out.end());
}

std::vector<uint8_t> encodeQuasarRequestMutation(int64_t session_id, const QuasarKeeperReq & req)
{
    String out;
    out.reserve(256 + req.path.size() + req.data.size() * 2);
    out += "{\"kind\":";
    out += std::to_string(static_cast<uint8_t>(QuasarMutationKind::Request));
    if (session_id != 0)
    {
        out += ",\"session_id\":";
        out += std::to_string(session_id);
    }
    out += ",\"request\":";
    appendRequestJson(out, req);
    out.push_back('}');
    return std::vector<uint8_t>(out.begin(), out.end());
}

std::vector<uint8_t> encodeQuasarReadQuery(const QuasarKeeperReq & req)
{
    String out;
    out.reserve(128 + req.path.size());
    appendRequestJson(out, req);
    return std::vector<uint8_t>(out.begin(), out.end());
}

std::vector<uint8_t> encodeQuasarKeeperResponse(const QuasarKeeperResp & resp)
{
    String out;
    out.reserve(256 + resp.data.size() * 2);
    appendResponseJson(out, resp);
    return std::vector<uint8_t>(out.begin(), out.end());
}

std::optional<QuasarKeeperResp> decodeQuasarKeeperResponse(std::span<const uint8_t> raw)
{
    if (raw.empty())
        return std::nullopt;
    JsonParser p{std::string_view(reinterpret_cast<const char *>(raw.data()), raw.size()), 0};
    QuasarKeeperResp resp;
    if (!p.parseResponse(resp))
        return std::nullopt;
    return resp;
}

std::vector<std::pair<String, Event>> extractWatchTriggersFromMutationPayload(std::span<const uint8_t> payload)
{
    std::vector<std::pair<String, Event>> triggers;
    if (payload.empty())
        return triggers;

    JsonParser p{std::string_view(reinterpret_cast<const char *>(payload.data()), payload.size()), 0};
    if (!p.consume('{'))
        return triggers;
    if (p.consume('}'))
        return triggers;

    while (true)
    {
        String key;
        if (!p.parseString(key) || !p.consume(':'))
            break;
        if (key == "request")
        {
            p.parseRequestForTriggers(triggers);
        }
        else if (!p.skipValue())
        {
            break;
        }
        if (p.consume(','))
            continue;
        break;
    }
    return triggers;
}

}
