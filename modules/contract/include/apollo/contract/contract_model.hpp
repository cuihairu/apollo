/**
 * @file contract_model.hpp
 * @brief Data model for the Entity contract (docs/36 decisions #3/#5; sdk-contract §2; xml-generation §4).
 *
 * The model deliberately contains no persistence fields -- the contract only answers
 * "how data travels on the wire"; storage semantics (SYNC_DB, column promotion,
 * journal) live entirely in the server-private storage.xml (docs/18 §5). AttrDef has
 * no persist/column members, and storage vocabulary is rejected right in the parser
 * (covered by tests).
 */

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace apollo::contract {

/// 8-bit mask of synchronization visibility domains (the wire subset of docs/05 §6.3:698-706).
/// SYNC_DB(0x04) is storage semantics and stays out of the contract -- the parser
/// explicitly rejects that token (decision #5).
inline constexpr uint8_t kSyncAppr      = 0x01;  ///< appearance change -> AOI broadcast
inline constexpr uint8_t kSyncProp      = 0x02;  ///< property change -> AOI broadcast
inline constexpr uint8_t kSyncDbBanned  = 0x04;  ///< placeholder: banned in contracts (belongs to storage.xml)
inline constexpr uint8_t kSyncSelf      = 0x08;  ///< sync to self only
inline constexpr uint8_t kSyncTeam      = 0x10;  ///< sync to the team
inline constexpr uint8_t kSyncGuild     = 0x20;  ///< sync to the guild
inline constexpr uint8_t kSyncWorld     = 0x40;  ///< broadcast to the whole world
inline constexpr uint8_t kSyncImmediate = 0x80;  ///< sync immediately (skip batching)

inline constexpr uint8_t kSyncNone = 0x00;

/// Wire type set (one-to-one with the apollo.xsd PrimitiveType enum)
enum class WireType : uint8_t {
    Bool = 0,
    Int32,
    Int64,
    Float,
    Double,
    String,
    Bytes,
    StringList,
    Int64List,
};

/// Type alias (attrs.xml <alias>): just a name for a primitive; introduces no new wire type.
struct TypeAlias {
    std::string name;
    std::string underlying;
    std::string desc;
};

/// Attribute definition (attrs.xml <attr>)
struct AttrDef {
    uint16_t id = 0;
    std::string name;
    std::string typeName;   ///< source spelling (primitive name or alias)
    WireType type = WireType::Int64;
    uint8_t syncMask = kSyncNone;
    std::string channel = "attributes";
    std::vector<std::string> predict;  ///< set of prediction-permission tokens
    std::string defaultValue;
    std::string desc;
    /// slice container declaration surface (named in attribute-sync §2.2 batch 10):
    /// sliceCount > 0 means this attribute is a container base (the base itself
    /// carries length-slot semantics, slot 0); slot space = (slot << 16) | id,
    /// with data slots 1..sliceCount (combined-id discipline, attribute-sync §7.1).
    uint16_t sliceCount = 0;
    std::string sliceType;  ///< slot element type name (primitive or alias); empty = not a container
    std::string sourceFile;  ///< for diagnostics
};

/// Message direction
enum class Direction : uint8_t { C2S = 0, S2C, P2P };

/// Message domain (sdk-contract §11.3 client/internal partitioning: the domain is
/// a logical attribute on the message, not a physical file). The client domain is
/// visible to clients (projected into the client bin/semantic); the internal domain
/// is server-private.
enum class MsgDomain : uint8_t { Client = 0, Internal };

/// Message binding route (sdk-contract §10.6 v3 two-way message split):
/// native = framework fixed message family (schema does not vary with contracts,
/// built-in strongly typed code guards the hot path);
/// reflect = business messages (bin reflection + contract.lua routing -> Lua handler).
/// "Where reflection is decoded" is an assembly choice, deliberately kept out of
/// the contract (§10.6 appendix: both decoding options cause zero contract forks).
enum class MsgBinding : uint8_t { Native = 0, Reflect };

/// Message field (messages.xml <field>)
struct FieldDef {
    std::string name;
    std::string typeName;
    WireType type = WireType::Int64;
    std::string desc;
};

/// Message definition (messages.xml <msg>)
struct MsgDef {
    uint16_t id = 0;
    std::string name;
    Direction dir = Direction::C2S;
    std::string channel;
    MsgDomain domain = MsgDomain::Client;
    /// Default resolved by channel (§10.6 v3): movement/attributes/control=native,
    /// events=reflect. Filled in by the parser; canonical serialization always writes
    /// the resolved value (a prerequisite for the round-trip fixed point).
    MsgBinding binding = MsgBinding::Native;
    std::vector<FieldDef> fields;
    std::string desc;
    std::string sourceFile;
};

/// Entity definition (entities.xml <entity>, single inheritance, expanded at generation time)
struct EntityDef {
    std::string name;
    std::string parent;  ///< empty = root
    std::string desc;
    /// Attribute names declared on this entity itself (<attr name="..."/> children,
    /// in declaration order -- contract files may bind attributes starting with
    /// the G-6 expansion batch).
    std::vector<std::string> ownAttrs;
    /// Fully expanded attribute ids (including the ancestor-chain union), filled
    /// in by the parser's semantic layer, ascending by id. A child declaration
    /// duplicating the ancestor union is an error (inheritance already brings it
    /// along) -- the expanded set never contains duplicates.
    std::vector<uint16_t> flattenedAttrs;
    /// Ancestor chain expanded at generation time (root first, excluding self)
    /// -- §16.7.2 "inheritance is flattened at generation time".
    std::vector<std::string> ancestors;
    std::string sourceFile;
};

/// Error code (errors.xml <error>)
struct ErrorDef {
    int32_t code = 0;
    std::string name;
    std::string desc;
    std::string sourceFile;
};

/// Attribute ID partition ranges (docs/05 §6.1). A contract attr.id must fall within one of these ranges.
struct AttrSegment {
    uint16_t lo;
    uint16_t hi;
    const char* name;
};

inline constexpr AttrSegment kAttrSegments[] = {
    {1,   99,  "基础属性"},
    {100, 199, "战斗属性"},
    {200, 299, "元素属性"},
    {300, 399, "状态属性"},
    {400, 499, "特殊属性"},
    {500, 599, "PvP 属性"},
    {600, 699, "外观属性"},
    {700, 799, "社交属性"},
    {800, 899, "状态标记"},
};

/// Message ID partition by domain (sdk-contract §11.3 ①). The original design
/// left the range values open ("fix when implemented"); this batch (the first
/// P2 reflection backend batch) pins them: client 1-899 (aligning with the
/// conventional cap of the attr ranges), internal 900+. Within each range
/// additions and deletions are free, without shifting the other side's layout
/// (a countermeasure against KBE's single-allocation-table failure mode).
/// The range constraint on id vs. domain is a cross-attribute rule that XSD
/// cannot express -- it lives in layer ② of the generator.
struct MsgSegment {
    uint16_t lo;
    uint16_t hi;
    const char* name;
};

inline constexpr MsgSegment kMsgSegments[] = {
    {1,    899,   "client 域（对客户端可见）"},
    {900,  65535, "internal 域（服务端私有）"},
};

/// An entire contract (aggregate model of the four files + version)
struct Contract {
    uint16_t version = 0;
    std::vector<TypeAlias> aliases;   ///< ascending by name
    std::vector<AttrDef> attrs;       ///< ascending by id
    std::vector<MsgDef> msgs;         ///< ascending by id
    std::vector<EntityDef> entities;  ///< ascending by name
    std::vector<ErrorDef> errors;     ///< ascending by code
    std::string sourceDir;            ///< contract directory (for diagnostics)
};

const char* wireTypeToString(WireType t);
bool parseWireType(const std::string& name, WireType& out);
const char* directionToString(Direction d);
const char* msgDomainToString(MsgDomain d);
const char* msgBindingToString(MsgBinding b);

/// Default binding by channel (sdk-contract §10.6 v3): movement/attributes/control ->
/// native (framework fixed message family), events -> reflect (business messages).
MsgBinding defaultBindingForChannel(const std::string& channel);

/// Mask <-> token conversion (canonical order APPR PROP SELF TEAM GUILD WORLD IMMEDIATE)
uint8_t syncTokensToMask(const std::vector<std::string>& tokens);
std::vector<std::string> syncMaskToTokens(uint8_t mask);

bool operator==(const TypeAlias& a, const TypeAlias& b);
bool operator==(const AttrDef& a, const AttrDef& b);
bool operator==(const FieldDef& a, const FieldDef& b);
bool operator==(const MsgDef& a, const MsgDef& b);
bool operator==(const EntityDef& a, const EntityDef& b);
bool operator==(const ErrorDef& a, const ErrorDef& b);
bool operator==(const Contract& a, const Contract& b);

}  // namespace apollo::contract
