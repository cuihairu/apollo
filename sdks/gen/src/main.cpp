/**
 * @file main.cpp
 * @brief apollo-gen — contract generator (sdks/contract → sdks/cpp/generated).
 *
 * Outputs (v2 batch: + three reflection-backend artifacts, sdk-contract
 * §10.3/§10.6 v3, §11 domain split):
 *   apollo_contract.h     — C++ header: AttrId/MsgId enums, sync bit constants,
 *                           Attr/Msg/Entity metadata constexpr tables (Msg
 *                           carries domain/binding), schema_hash
 *   apollo_contract.json  — full JSON projection (input for the later
 *                           Unity/Cocos batches; nlohmann ordered)
 *   contract.lua          — server Lua contract table (attr table/message
 *                           routing/write whitelist — the semantic data in
 *                           Lua form, require-and-go; scripting-lua §3.4
 *                           load/hot-swap carrier)
 *   semantic.json         — client semantic_small piece (§11.6: client-domain
 *                           messages/predict table/attr id→name/error codes —
 *                           domain-filtered projection §11.3 ③)
 *   contract_route.json   — C++ frame route list (§10.6 appendix: msg
 *                           id→name/dir/domain/binding/handler — shared by id
 *                           dispatch, uplink whitelist and domain filtering,
 *                           shared by both decoding paths, one contract with
 *                           no fork)
 *
 * Hash carrying face (§11.3 ②/§11.6): server artifacts (.h/.json/contract.lua/
 * route/full proto) carry schema_hash + client_hash + internal_hash; client
 * package members (semantic.json/client proto) carry only client_hash — after
 * an internal-only change, client package bytes stay unchanged file by file
 * (dist/client/<client_hash>/ directory immutability).
 *
 * Implementation contract (xml-generation §4): no hand-built AST — the IR
 * (Contract) is the core asset, and every artifact is a thin "read IR →
 * render text" writer; contract.lua is a Lua table-literal dump of the IR
 * (data, not code).
 * Lua handler name convention = message name (handlers only exist for
 * reflect-bound business messages; the native framework family is handled
 * by built-in C++ and never goes through Lua).
 *
 * Determinism discipline (the prerequisite for diff-stability tests): no
 * timestamps, no random ordering — elements ascend by id/name/code, attribute
 * order is fixed, and the generator version string is written explicitly into
 * both the file header and the hash.
 *
 * Exit codes: 0 success; 1 contract validation failure (all issues printed
 * in aggregate); 2 argument/artifact comparison failure.
 */

#include "apollo/contract/contract_hash.hpp"
#include "apollo/contract/contract_model.hpp"
#include "apollo/contract/contract_parser.hpp"
#include "apollo/contract/contract_writer.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>
#include <string>

namespace fs = std::filesystem;
using nlohmann::ordered_json;
using namespace apollo::contract;

namespace {

constexpr char kGeneratorVersion[] = "apollo-gen 0.2.0";

// ------------------------------------------------------------ text tools

std::string cEscape(const std::string& s) {
    std::string out;
    for (char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    std::ostringstream os;
                    os << "\\x" << std::hex << std::setw(2) << std::setfill('0')
                       << static_cast<int>(static_cast<unsigned char>(c));
                    out += os.str();
                } else {
                    out += c;
                }
        }
    }
    return out;
}

const char* wtLiteral(WireType t) {
    switch (t) {
        case WireType::Bool: return "WireType::Bool";
        case WireType::Int32: return "WireType::Int32";
        case WireType::Int64: return "WireType::Int64";
        case WireType::Float: return "WireType::Float";
        case WireType::Double: return "WireType::Double";
        case WireType::String: return "WireType::String";
        case WireType::Bytes: return "WireType::Bytes";
        case WireType::StringList: return "WireType::StringList";
        case WireType::Int64List: return "WireType::Int64List";
    }
    return "WireType::Int64";
}

std::string joinTokens(const std::vector<std::string>& toks) {
    std::string s;
    for (size_t i = 0; i < toks.size(); ++i) {
        if (i) s += ' ';
        s += toks[i];
    }
    return s;
}

// -------------------------------------------------------- C++ header output

std::string renderHeader(const Contract& c, const std::string& hash,
                         const std::string& clientHash, const std::string& internalHash) {
    std::ostringstream os;
    os << "// Generated by " << kGeneratorVersion << " from sdks/contract — DO NOT EDIT.\n";
    os << "// schema_hash: " << hash << "\n";
    os << "#pragma once\n\n";
    os << "#include <cstddef>\n#include <cstdint>\n\n";
    os << "namespace apollo::contract::gen {\n\n";
    os << "inline constexpr uint16_t kContractVersion = " << c.version << ";\n";
    os << "inline constexpr const char* kSchemaHash = \"" << hash << "\";\n";
    os << "// Dual-domain hash (sdk-contract §11.3 ②): the handshake sends\n";
    os << "// kClientHash (the client package fingerprint — internal-only changes do\n";
    os << "// not move it: the handshake stays stable and client packages are not\n";
    os << "// re-sent); kInternalHash is asserted server-side within the same\n";
    os << "// deployment batch; full identity (including version) remains\n";
    os << "// kSchemaHash.\n";
    os << "inline constexpr const char* kClientHash = \"" << clientHash << "\";\n";
    os << "inline constexpr const char* kInternalHash = \"" << internalHash << "\";\n";
    os << "inline constexpr const char* kGeneratorVersion = \"" << kGeneratorVersion
       << "\";\n\n";

    os << "// 8-bit sync-visibility-domain mask (docs/05 §6.3). SYNC_DB(0x04) is\n";
    os << "// storage semantics kept in the server-private storage.xml — the\n";
    os << "// contract layer rejects that bit (docs/36 decision #5).\n";
    os << "inline constexpr uint8_t kSyncAppr      = 0x01;\n";
    os << "inline constexpr uint8_t kSyncProp      = 0x02;\n";
    os << "inline constexpr uint8_t kSyncDbBanned  = 0x04;  // contract-banned bit\n";
    os << "inline constexpr uint8_t kSyncSelf      = 0x08;\n";
    os << "inline constexpr uint8_t kSyncTeam      = 0x10;\n";
    os << "inline constexpr uint8_t kSyncGuild     = 0x20;\n";
    os << "inline constexpr uint8_t kSyncWorld     = 0x40;\n";
    os << "inline constexpr uint8_t kSyncImmediate = 0x80;\n\n";

    os << "enum class WireType : uint8_t {\n";
    os << "    Bool = 0, Int32, Int64, Float, Double, String, Bytes, StringList, Int64List,\n";
    os << "};\n\n";

    os << "enum class MsgDir : uint8_t { C2S = 0, S2C, P2P };\n\n";

    os << "// Internal/external domain split (sdk-contract §11.3): client 1-899 /\n";
    os << "// internal 900+ (range validation lives in the generator).\n";
    os << "enum class MsgDomain : uint8_t { Client = 0, Internal };\n\n";
    os << "// Binding routes (§10.6 v3): native = framework-fixed message family\n";
    os << "// (built-in strong typing guards the hot path); reflect = business\n";
    os << "// messages (bin reflection + contract.lua routing → Lua handler).\n";
    os << "enum class MsgBinding : uint8_t { Native = 0, Reflect };\n\n";

    os << "enum class AttrId : uint16_t {\n";
    for (const auto& a : c.attrs) os << "    " << a.name << " = " << a.id << ",\n";
    os << "};\n\n";

    os << "enum class MsgId : uint16_t {\n";
    for (const auto& m : c.msgs) os << "    " << m.name << " = " << m.id << ",\n";
    os << "};\n\n";

    os << "struct AttrMeta {\n";
    os << "    AttrId id;\n    const char* name;\n    WireType type;\n    uint8_t sync;\n";
    os << "    const char* channel;\n    const char* predict;\n    const char* defaultValue;\n";
    os << "    const char* desc;\n";
    os << "    uint16_t sliceCount;   ///< >0 = slice container base (attribute-sync §2.2)\n";
    os << "    const char* sliceType;  ///< slot element type name (non-container = \"\")\n};\n";
    os << "inline constexpr AttrMeta kAttrs[] = {\n";
    for (const auto& a : c.attrs) {
        os << "    {AttrId::" << a.name << ", \"" << a.name << "\", " << wtLiteral(a.type)
           << ", 0x" << std::hex << std::setw(2) << std::setfill('0')
           << static_cast<int>(a.syncMask) << std::dec << ", \"" << a.channel << "\", \""
           << cEscape(joinTokens(a.predict)) << "\", \"" << cEscape(a.defaultValue)
           << "\", \"" << cEscape(a.desc) << "\", " << a.sliceCount << ", \""
           << cEscape(a.sliceType) << "\"},\n";
    }
    os << "};\n";
    os << "inline constexpr size_t kAttrCount = sizeof(kAttrs) / sizeof(kAttrs[0]);\n\n";

    os << "struct MsgField {\n    const char* name;\n    WireType type;\n    const char* desc;\n};\n";
    for (const auto& m : c.msgs) {
        if (m.fields.empty()) continue;
        os << "inline constexpr MsgField kFields_" << m.name << "[] = {\n";
        for (const auto& f : m.fields) {
            os << "    {\"" << f.name << "\", " << wtLiteral(f.type) << ", \""
               << cEscape(f.desc) << "\"},\n";
        }
        os << "};\n";
    }
    os << "struct MsgMeta {\n";
    os << "    MsgId id;\n    const char* name;\n    MsgDir dir;\n    const char* channel;\n";
    os << "    MsgDomain domain;\n    MsgBinding binding;\n";
    os << "    const MsgField* fields;\n    size_t fieldCount;\n    const char* desc;\n};\n";
    os << "inline constexpr MsgMeta kMsgs[] = {\n";
    for (const auto& m : c.msgs) {
        std::string dirLit = m.dir == Direction::C2S
                                 ? "MsgDir::C2S"
                                 : (m.dir == Direction::S2C ? "MsgDir::S2C" : "MsgDir::P2P");
        std::string domainLit =
            m.domain == MsgDomain::Client ? "MsgDomain::Client" : "MsgDomain::Internal";
        std::string bindingLit =
            m.binding == MsgBinding::Native ? "MsgBinding::Native" : "MsgBinding::Reflect";
        os << "    {MsgId::" << m.name << ", \"" << m.name << "\", " << dirLit << ", \""
           << m.channel << "\", " << domainLit << ", " << bindingLit << ", "
           << (m.fields.empty() ? "nullptr, 0" : ("kFields_" + m.name + ", sizeof(kFields_" +
                                                  m.name + ") / sizeof(kFields_" + m.name + "[0])"))
           << ", \"" << cEscape(m.desc) << "\"},\n";
    }
    os << "};\n";
    os << "inline constexpr size_t kMsgCount = sizeof(kMsgs) / sizeof(kMsgs[0]);\n\n";

    os << "// Inheritance is flattened at generation time (§16.7.2): ancestors are\n";
    os << "// root-first; attrs = own declarations ∪ the ancestor-chain union (G-6\n";
    os << "// expansion batch, ascending by attr id with no duplicates — a child\n";
    os << "// re-declaration is rejected at the parse layer).\n";
    os << "struct EntityMeta {\n";
    os << "    const char* name;\n    const char* parent;\n";
    os << "    const char* const* ancestors;\n    size_t ancestorCount;\n";
    os << "    const AttrId* attrs;\n    size_t attrCount;\n    const char* desc;\n";
    os << "};\n";
    std::map<uint16_t, std::string> attrNameById;
    for (const auto& a : c.attrs) attrNameById.emplace(a.id, a.name);
    for (const auto& e : c.entities) {
        if (e.ancestors.empty()) continue;
        os << "inline constexpr const char* kAncestors_" << e.name << "[] = {";
        for (size_t i = 0; i < e.ancestors.size(); ++i) {
            if (i) os << ", ";
            os << "\"" << e.ancestors[i] << "\"";
        }
        os << "};\n";
    }
    for (const auto& e : c.entities) {
        if (e.flattenedAttrs.empty()) continue;
        os << "inline constexpr AttrId kEntityAttrs_" << e.name << "[] = {";
        for (size_t i = 0; i < e.flattenedAttrs.size(); ++i) {
            auto it = attrNameById.find(e.flattenedAttrs[i]);
            if (i) os << ", ";
            os << "AttrId::" << (it != attrNameById.end() ? it->second : "??");
        }
        os << "};\n";
    }
    os << "inline constexpr EntityMeta kEntities[] = {\n";
    for (const auto& e : c.entities) {
        os << "    {\"" << e.name << "\", \"" << e.parent << "\", "
           << (e.ancestors.empty()
                   ? "nullptr, 0"
                   : ("kAncestors_" + e.name + ", sizeof(kAncestors_" + e.name +
                      ") / sizeof(kAncestors_" + e.name + "[0])"))
           << ", "
           << (e.flattenedAttrs.empty()
                   ? "nullptr, 0"
                   : ("kEntityAttrs_" + e.name + ", sizeof(kEntityAttrs_" + e.name +
                      ") / sizeof(kEntityAttrs_" + e.name + "[0])"))
           << ", \"" << cEscape(e.desc) << "\"},\n";
    }
    os << "};\n";
    os << "inline constexpr size_t kEntityCount = sizeof(kEntities) / sizeof(kEntities[0]);\n\n";

    os << "struct ErrorMeta {\n    int32_t code;\n    const char* name;\n    const char* desc;\n};\n";
    os << "inline constexpr ErrorMeta kErrors[] = {\n";
    for (const auto& e : c.errors) {
        os << "    {" << e.code << ", \"" << e.name << "\", \"" << cEscape(e.desc) << "\"},\n";
    }
    os << "};\n";
    os << "inline constexpr size_t kErrorCount = sizeof(kErrors) / sizeof(kErrors[0]);\n\n";

    os << "static_assert(sizeof(kAttrs) / sizeof(kAttrs[0]) == kAttrCount);\n";
    os << "}  // namespace apollo::contract::gen\n";
    return os.str();
}

// -------------------------------------------------------- JSON output

std::string renderJson(const Contract& c, const std::string& hash, const std::string& clientHash,
                       const std::string& internalHash) {
    ordered_json j;
    j["generator"] = kGeneratorVersion;
    j["schema_hash"] = hash;
    j["client_hash"] = clientHash;
    j["internal_hash"] = internalHash;
    j["contract_version"] = c.version;

    ordered_json aliases = ordered_json::array();
    for (const auto& a : c.aliases) {
        aliases.push_back(ordered_json{{"name", a.name}, {"type", a.underlying}, {"desc", a.desc}});
    }
    j["aliases"] = aliases;

    ordered_json attrs = ordered_json::array();
    for (const auto& a : c.attrs) {
        ordered_json tokens = ordered_json::array();
        for (const auto& t : syncMaskToTokens(a.syncMask)) tokens.push_back(t);
        ordered_json predict = ordered_json::array();
        for (const auto& t : a.predict) predict.push_back(t);
        attrs.push_back(ordered_json{
            {"id", a.id},
            {"name", a.name},
            {"type", a.typeName},
            {"wire_type", wireTypeToString(a.type)},
            {"sync", tokens},
            {"sync_mask", a.syncMask},
            {"channel", a.channel},
            {"predict", predict},
            {"default", a.defaultValue.empty() ? ordered_json(nullptr) : ordered_json(a.defaultValue)},
            {"slice_count", a.sliceCount},
            {"slice_type", a.sliceType.empty() ? ordered_json(nullptr) : ordered_json(a.sliceType)},
            {"desc", a.desc},
        });
    }
    j["attrs"] = attrs;

    ordered_json msgs = ordered_json::array();
    for (const auto& m : c.msgs) {
        ordered_json fields = ordered_json::array();
        for (const auto& f : m.fields) {
            fields.push_back(ordered_json{{"name", f.name},
                                          {"type", f.typeName},
                                          {"wire_type", wireTypeToString(f.type)},
                                          {"desc", f.desc}});
        }
        msgs.push_back(ordered_json{{"id", m.id},
                                    {"name", m.name},
                                    {"dir", directionToString(m.dir)},
                                    {"channel", m.channel},
                                    {"domain", msgDomainToString(m.domain)},
                                    {"binding", msgBindingToString(m.binding)},
                                    {"fields", fields},
                                    {"desc", m.desc}});
    }
    j["messages"] = msgs;

    ordered_json entities = ordered_json::array();
    std::map<uint16_t, std::string> attrNameById;
    for (const auto& a : c.attrs) attrNameById.emplace(a.id, a.name);
    for (const auto& e : c.entities) {
        ordered_json ancestors = ordered_json::array();
        for (const auto& a : e.ancestors) ancestors.push_back(a);
        ordered_json ownAttrs = ordered_json::array();
        for (const auto& a : e.ownAttrs) ownAttrs.push_back(a);
        // Expanded face (including the ancestor-chain union, ascending by id)
        // — the server full projection; the client face carries no entity
        // table under §11.3 ③ domain filtering (entities belong to the
        // internal-domain bundle).
        ordered_json attrs = ordered_json::array();
        for (const auto id : e.flattenedAttrs) {
            auto it = attrNameById.find(id);
            attrs.push_back(ordered_json{{"id", id},
                                         {"name", it != attrNameById.end() ? it->second : ""}});
        }
        entities.push_back(ordered_json{{"name", e.name},
                                        {"parent", e.parent},
                                        {"ancestors", ancestors},
                                        {"own_attrs", ownAttrs},
                                        {"attrs", attrs},
                                        {"desc", e.desc}});
    }
    j["entities"] = entities;

    ordered_json errors = ordered_json::array();
    for (const auto& e : c.errors) {
        errors.push_back(ordered_json{{"code", e.code}, {"name", e.name}, {"desc", e.desc}});
    }
    j["errors"] = errors;

    return j.dump(2) + "\n";
}

// -------------------------------------------------------- Lua contract table output

std::string luaEscape(const std::string& s) {
    std::string out;
    for (char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    // the Lua 5.4 \xXX escape eats exactly two hex digits
                    std::ostringstream os;
                    os << "\\x" << std::hex << std::setw(2) << std::setfill('0')
                       << static_cast<int>(static_cast<unsigned char>(c));
                    out += os.str();
                } else {
                    out += c;
                }
        }
    }
    return out;
}

void luaStringArray(std::ostringstream& os, const std::vector<std::string>& toks) {
    os << "{";
    for (size_t i = 0; i < toks.size(); ++i) {
        if (i) os << ", ";
        os << '"' << luaEscape(toks[i]) << '"';
    }
    os << "}";
}

/// Lua contract table (contract.lua): a Lua table-literal dump of the IR —
/// data, not code, require-and-go
/// (sdk-contract §10.3 v3 / §10.6 v3; scripting-lua §3.4 load/hot-swap carrier).
/// Handler name convention = message name (only reflect business messages have
/// a Lua handler).
std::string renderContractLua(const Contract& c, const std::string& hash,
                              const std::string& clientHash, const std::string& internalHash) {
    std::ostringstream os;
    os << "-- Generated by " << kGeneratorVersion << " from sdks/contract — DO NOT EDIT.\n";
    os << "-- schema_hash: " << hash << "\n";
    os << "-- Contract table (sdk-contract §10.6 v3 / scripting-lua §3.4): data, not\n";
    os << "-- code, require-and-go.\n";
    os << "-- Loading and hot-swap follow the scripting-lua §3.2 table-swap protocol;\n";
    os << "-- load-time consistency gates (bin message set ↔ this table's routes,\n";
    os << "-- entry by entry, and whitelist existence) run on the server startup side.\n\n";
    os << "local M = {}\n\n";
    os << "M.version = " << c.version << "\n";
    os << "M.schema_hash = \"" << hash << "\"\n";
    os << "-- Dual-domain hash (§11.3 ②): the handshake compares client_hash;\n";
    os << "-- internal_hash is for the server's same-deployment-batch assertion\n";
    os << "-- (consumed by the load-time gate; see the M.msgs comment).\n";
    os << "M.client_hash = \"" << clientHash << "\"\n";
    os << "M.internal_hash = \"" << internalHash << "\"\n\n";

    os << "-- Attribute table (id → metadata; sync is a token array, mask semantics\n";
    os << "-- live on the server collection side)\n";
    os << "M.attrs = {\n";
    for (const auto& a : c.attrs) {
        os << "  [" << a.id << "] = { name = \"" << luaEscape(a.name) << "\", type = \""
           << luaEscape(a.typeName) << "\", sync = ";
        luaStringArray(os, syncMaskToTokens(a.syncMask));
        os << ", channel = \"" << luaEscape(a.channel) << "\", predict = ";
        luaStringArray(os, a.predict);
        if (!a.defaultValue.empty()) {
            os << ", default = \"" << luaEscape(a.defaultValue) << "\"";
        }
        if (a.sliceCount != 0) {
            os << ", slice_count = " << a.sliceCount << ", slice_type = \""
               << luaEscape(a.sliceType) << "\"";
        }
        os << " },\n";
    }
    os << "}\n\n";

    os << "-- Message routing (id → metadata). Only reflect business messages have\n";
    os << "-- a handler (convention = message name; the Lua module header's handles:\n";
    os << "-- declaration must match, and a missing one is a startup failure);\n";
    os << "-- the native framework family is handled by built-in C++, not via Lua.\n";
    os << "M.msgs = {\n";
    for (const auto& m : c.msgs) {
        os << "  [" << m.id << "] = { name = \"" << luaEscape(m.name) << "\", dir = \""
           << directionToString(m.dir) << "\", channel = \"" << luaEscape(m.channel)
           << "\", domain = \"" << msgDomainToString(m.domain) << "\", binding = \""
           << msgBindingToString(m.binding) << "\"";
        if (m.binding == MsgBinding::Reflect) {
            os << ", handler = \"" << luaEscape(m.name) << "\"";
        }
        os << ", fields = {\n";
        for (const auto& f : m.fields) {
            os << "    { name = \"" << luaEscape(f.name) << "\", type = \""
               << luaEscape(f.typeName) << "\" },\n";
        }
        os << "  } },\n";
    }
    os << "}\n\n";

    os << "-- Flat route table (§3.4 load face: id → handler name, required by\n";
    os << "-- load_contract).\n";
    os << "-- One-to-one with the reflect entries in M.msgs (handler convention =\n";
    os << "-- message name); the load-time gate checks entry by entry (swap refused\n";
    os << "-- if bin has a message with no Lua handler).\n";
    os << "M.routes = {\n";
    for (const auto& m : c.msgs) {
        if (m.binding != MsgBinding::Reflect) continue;
        os << "  [" << m.id << "] = \"" << luaEscape(m.name) << "\",\n";
    }
    os << "}\n\n";

    os << "-- Entity table (name → metadata; G-6 generation-time expansion:\n";
    os << "-- attrs = own declarations ∪ ancestor-chain union, ascending by attr id).\n";
    os << "M.entities = {\n";
    for (const auto& e : c.entities) {
        os << "  [\"" << luaEscape(e.name) << "\"] = { parent = \""
           << luaEscape(e.parent) << "\", ancestors = ";
        luaStringArray(os, e.ancestors);
        os << ", attrs = {";
        for (size_t i = 0; i < e.flattenedAttrs.size(); ++i) {
            if (i) os << ", ";
            os << e.flattenedAttrs[i];
        }
        os << "} },\n";
    }
    os << "}\n\n";

    os << "-- Script write whitelist (sdk-contract §5: attributes whose predict\n";
    os << "-- contains client_predicted).\n";
    os << "-- §3.4 data form: an array of attr ids (integers) — fed directly to\n";
    os << "-- run_attr_hook_window; names are reverse-looked-up through M.attrs, the\n";
    os << "-- mechanism is unchanged; at runtime intersect with server config).\n";
    os << "M.write_whitelist = {";
    bool firstWl = true;
    for (const auto& a : c.attrs) {
        bool clientPredicted =
            std::find(a.predict.begin(), a.predict.end(), "client_predicted") != a.predict.end();
        if (!clientPredicted) continue;
        if (!firstWl) os << ", ";
        os << a.id;
        firstWl = false;
    }
    os << "}\n\n";

    os << "-- Error codes (code → metadata)\n";
    os << "M.errors = {\n";
    for (const auto& e : c.errors) {
        os << "  [" << e.code << "] = { name = \"" << luaEscape(e.name) << "\", desc = \""
           << luaEscape(e.desc) << "\" },\n";
    }
    os << "}\n\n";
    os << "return M\n";
    return os.str();
}

/// Client semantic_small piece (semantic.json, §11.6): predict table /
/// attr id→name / error codes + the client-domain message list (§11.3 ③
/// domain-filtered projection — the internal domain stays out of the client
/// artifact face).
/// Carrying-face discipline: client package members carry only client_hash
/// and the generator identity — not the full schema_hash, not a hand-written
/// contract_version (both would be moved by internal-only changes, breaking
/// the byte immutability of files under dist/client/<client_hash>/; §11.6
/// manifest uses the same contract).
std::string renderSemanticJson(const Contract& c, const std::string& clientHash) {
    ordered_json j;
    j["generator"] = kGeneratorVersion;
    j["client_hash"] = clientHash;

    ordered_json msgs = ordered_json::array();
    for (const auto& m : c.msgs) {
        if (m.domain != MsgDomain::Client) continue;
        ordered_json fields = ordered_json::array();
        for (const auto& f : m.fields) {
            fields.push_back(ordered_json{{"name", f.name}, {"type", f.typeName}});
        }
        msgs.push_back(ordered_json{{"id", m.id},
                                    {"name", m.name},
                                    {"dir", directionToString(m.dir)},
                                    {"channel", m.channel},
                                    {"binding", msgBindingToString(m.binding)},
                                    {"fields", fields}});
    }
    j["messages"] = msgs;

    ordered_json predict = ordered_json::array();
    for (const auto& a : c.attrs) {
        if (a.predict.empty()) continue;
        ordered_json toks = ordered_json::array();
        for (const auto& t : a.predict) toks.push_back(t);
        predict.push_back(ordered_json{{"id", a.id}, {"name", a.name}, {"predict", toks}});
    }
    j["predict"] = predict;

    ordered_json names = ordered_json::object();
    for (const auto& a : c.attrs) names[std::to_string(a.id)] = a.name;
    j["attr_names"] = names;

    ordered_json errors = ordered_json::array();
    for (const auto& e : c.errors) {
        errors.push_back(ordered_json{{"code", e.code}, {"name", e.name}, {"desc", e.desc}});
    }
    j["errors"] = errors;

    return j.dump(2) + "\n";
}

/// C++ frame route list (contract_route.json, §10.6 appendix): msg id →
/// name/dir/channel/domain/binding/handler. Full set (including the internal
/// domain — domain filtering is a routing-layer query; the list itself is
/// server-private and complete); uplink whitelist = routes with dir==C2S and
/// domain==client.
/// Shared by both decoding paths (C++ reflection bridge / Lua-side decode) —
/// the artifact-face landing spot where the contract has no fork.
std::string renderContractRoute(const Contract& c, const std::string& hash,
                                const std::string& clientHash, const std::string& internalHash) {
    ordered_json j;
    j["generator"] = kGeneratorVersion;
    j["schema_hash"] = hash;
    j["client_hash"] = clientHash;
    j["internal_hash"] = internalHash;
    j["contract_version"] = c.version;

    ordered_json routes = ordered_json::array();
    for (const auto& m : c.msgs) {
        routes.push_back(ordered_json{{"id", m.id},
                                      {"name", m.name},
                                      {"dir", directionToString(m.dir)},
                                      {"channel", m.channel},
                                      {"domain", msgDomainToString(m.domain)},
                                      {"binding", msgBindingToString(m.binding)},
                                      {"handler", m.binding == MsgBinding::Reflect
                                                      ? ordered_json(m.name)
                                                      : ordered_json(nullptr)}});
    }
    j["routes"] = routes;

    return j.dump(2) + "\n";
}

// -------------------------------------------------------- proto output

/// WireType → proto type (sdk-contract §10.2.2 mapping table).
/// int32/int64 use sint (zigzag removes sign-transition spikes); aliases are
/// expanded to their underlying primitives at the parse layer — no special
/// cases (a basis-point count is always non-negative yet still goes through
/// sint64, an encoding tax traded for the single sint64 value bucket of
/// AttrDelta).
const char* protoTypeName(WireType t) {
    switch (t) {
        case WireType::Bool: return "bool";
        case WireType::Int32: return "sint32";
        case WireType::Int64: return "sint64";
        case WireType::Float: return "float";
        case WireType::Double: return "double";
        case WireType::String: return "string";
        case WireType::Bytes: return "bytes";
        case WireType::StringList: return "string";
        case WireType::Int64List: return "sint64";
    }
    return "sint64";
}

bool protoIsRepeated(WireType t) {
    return t == WireType::StringList || t == WireType::Int64List;
}

/// .proto golden (the protoc source; descriptor.bin is pinned by a single CI
/// protoc run — "proto is golden, not generated at build time", so developer
/// environments have zero protoc dependency).
/// Both projections share one renderer (§11.3 ③): full (server bin source)
/// and client-domain (client bin source) — one contract source, two artifact
/// faces, single source of truth intact. Carrying-face tiers: full carries
/// schema_hash + internal_hash (server anchors), the client projection
/// carries only client_hash (client package member discipline: this file's
/// bytes stay unchanged after internal-only changes — no bin re-send).
std::string renderProto(const Contract& c, const std::string& hash, const std::string& clientHash,
                        const std::string& internalHash, bool clientOnly) {
    std::ostringstream os;
    os << "// Generated by " << kGeneratorVersion << " from sdks/contract — DO NOT EDIT.\n";
    if (clientOnly) {
        os << "// client_hash: " << clientHash << "\n";
        os << "// client-domain projection (sdk-contract §11.3 ③): internal-domain\n";
        os << "// messages stay out of the client artifact face.\n";
    } else {
        os << "// schema_hash: " << hash << "\n";
        os << "// internal_hash: " << internalHash << "\n";
    }
    os << "// Field numbers 19000-19999 are protobuf's internal reserved range —\n";
    os << "// contract msg id ranges (client 1-899 / internal 900+) do not\n";
    os << "// intersect it, so it is banned. proto3's default zero bytes = field-\n";
    os << "// level optional.\n";
    os << "syntax = \"proto3\";\n\n";
    os << "package apollo;\n\n";

    bool anyMsg = false;
    for (const auto& m : c.msgs) {
        if (!clientOnly || m.domain == MsgDomain::Client) { anyMsg = true; break; }
    }
    if (anyMsg) {
        os << "// Message ids (same values as .h/.json/contract.lua/contract_route;\n";
        os << "// MSG_ID_NONE=0 is a placeholder because the first proto3 enum value\n";
        os << "// must be zero; enum values use the MSG_ prefix — protobuf enums are\n";
        os << "// package-level siblings, so a bare message name would collide with\n";
        os << "// the message definition).\n";
        os << "enum MsgId {\n";
        os << "  MSG_ID_NONE = 0;\n";
        for (const auto& m : c.msgs) {
            if (clientOnly && m.domain != MsgDomain::Client) continue;
            std::string upper;
            for (char ch : m.name) upper += static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
            os << "  MSG_" << upper << " = " << m.id << ";\n";
        }
        os << "}\n\n";
    }

    for (const auto& m : c.msgs) {
        if (clientOnly && m.domain != MsgDomain::Client) continue;
        os << "// dir=" << directionToString(m.dir) << " channel=" << m.channel
           << " domain=" << msgDomainToString(m.domain) << " binding="
           << msgBindingToString(m.binding);
        if (!m.desc.empty()) os << " — " << m.desc;
        os << "\n";
        os << "message " << m.name << " {\n";
        int fieldNo = 1;
        for (const auto& f : m.fields) {
            os << "  ";
            if (protoIsRepeated(f.type)) os << "repeated ";
            os << protoTypeName(f.type) << " " << f.name << " = " << fieldNo++ << ";";
            if (!f.desc.empty()) os << "  // " << f.desc;
            os << "\n";
        }
        os << "}\n\n";
    }
    return os.str();
}

// ------------------------------------------------------------ file IO

bool writeFile(const fs::path& p, const std::string& content) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream out{p, std::ios::binary | std::ios::trunc};
    if (!out) return false;
    out << content;
    return static_cast<bool>(out);
}

std::string readFile(const fs::path& p) {
    std::ifstream in{p, std::ios::binary};
    if (!in) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

/// Byte-by-byte comparison against the committed artifacts; on mismatch,
/// report the first divergence position (CI gate 2)
int checkAgainst(const fs::path& dir, const std::string& header, const std::string& json,
                 const std::string& lua, const std::string& semantic, const std::string& route,
                 const std::string& protoFull, const std::string& protoClient) {
    int failures = 0;
    struct Item {
        const char* name;
        const std::string& content;
    } items[] = {{"apollo_contract.h", header},
                 {"apollo_contract.json", json},
                 {"contract.lua", lua},
                 {"semantic.json", semantic},
                 {"contract_route.json", route},
                 {"apollo_contract.proto", protoFull},
                 {"apollo_contract_client.proto", protoClient}};
    for (const auto& it : items) {
        fs::path p = dir / it.name;
        std::string existing = readFile(p);
        if (existing.empty()) {
            std::cerr << "gen-check: 缺少生成产物 " << p << "（先运行 apollo_gen --out 提交基线）\n";
            ++failures;
            continue;
        }
        if (existing != it.content) {
            size_t pos = 0;
            while (pos < existing.size() && pos < it.content.size() &&
                   existing[pos] == it.content[pos]) {
                ++pos;
            }
            std::cerr << "gen-check: " << p << " 与提交版不一致（首个分歧 @ 字节 "
                      << pos << "）——契约已改、产物未再生成（CI 双闸之二）\n";
            ++failures;
        }
    }
    return failures == 0 ? 0 : 2;
}

void usage() {
    std::cerr << "用法: apollo_gen --contract <dir> [--out <dir> | --check <dir> | --stdout]\n"
              << "  --contract  契约目录（sdks/contract）\n"
              << "  --out       生成产物目录（sdks/cpp/generated）\n"
              << "  --check     与既有产物逐字节比对（CI 闸二；不一致退出码 2）\n"
              << "  --stdout    打印产物到标准输出\n";
}

}  // namespace

int main(int argc, char** argv) {
    std::string contractDir, outDir, checkDir;
    bool toStdout = false;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto next = [&]() -> std::string {
            return (i + 1 < argc) ? std::string(argv[++i]) : std::string();
        };
        if (arg == "--contract") contractDir = next();
        else if (arg == "--out") outDir = next();
        else if (arg == "--check") checkDir = next();
        else if (arg == "--stdout") toStdout = true;
        else {
            std::cerr << "未知参数: " << arg << "\n";
            usage();
            return 2;
        }
    }
    if (contractDir.empty() || (!outDir.empty() + !checkDir.empty() + toStdout != 1)) {
        usage();
        return 2;
    }

    ParseResult r = parseContractDirectory(contractDir);
    if (!r.ok()) {
        std::cerr << "契约校验失败（" << r.errorCount() << " 项，聚合报错）：\n" << r.report()
                  << "\n";
        return 1;
    }

    const std::string hash = computeSchemaHash(r.contract, kGeneratorVersion);
    const std::string clientHash =
        computeDomainHash(r.contract, kGeneratorVersion, MsgDomain::Client);
    const std::string internalHash =
        computeDomainHash(r.contract, kGeneratorVersion, MsgDomain::Internal);
    const std::string header = renderHeader(r.contract, hash, clientHash, internalHash);
    const std::string json = renderJson(r.contract, hash, clientHash, internalHash);
    const std::string lua = renderContractLua(r.contract, hash, clientHash, internalHash);
    const std::string semantic = renderSemanticJson(r.contract, clientHash);
    const std::string route = renderContractRoute(r.contract, hash, clientHash, internalHash);
    const std::string protoFull = renderProto(r.contract, hash, clientHash, internalHash, false);
    const std::string protoClient = renderProto(r.contract, hash, clientHash, internalHash, true);

    if (toStdout) {
        std::cout << header << "\n" << json << "\n" << lua << "\n" << semantic << "\n" << route
                  << "\n" << protoFull << "\n" << protoClient;
        return 0;
    }
    if (!checkDir.empty()) {
        return checkAgainst(checkDir, header, json, lua, semantic, route, protoFull, protoClient);
    }

    fs::path out{outDir};
    struct OutItem {
        const char* name;
        const std::string& content;
    } outItems[] = {{"apollo_contract.h", header},
                    {"apollo_contract.json", json},
                    {"contract.lua", lua},
                    {"semantic.json", semantic},
                    {"contract_route.json", route},
                    {"apollo_contract.proto", protoFull},
                    {"apollo_contract_client.proto", protoClient}};
    for (const auto& it : outItems) {
        if (!writeFile(out / it.name, it.content)) {
            std::cerr << "写出失败: " << (out / it.name) << "\n";
            return 2;
        }
    }
    std::cout << "apollo-gen: " << r.contract.attrs.size() << " attrs, "
              << r.contract.msgs.size() << " msgs, " << r.contract.entities.size()
              << " entities → " << out << " (schema_hash " << hash.substr(0, 16)
              << "..., client_hash " << clientHash.substr(0, 16) << "..., internal_hash "
              << internalHash.substr(0, 16) << "...)\n";
    return 0;
}
