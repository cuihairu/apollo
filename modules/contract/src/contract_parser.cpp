/**
 * @file contract_parser.cpp
 * @brief Strict contract parsing implementation: structural whitelist + semantic
 * rules + aggregated diagnostics.
 *
 * Layering (xml-generation §5):
 *  - Structural layer (strictWalk): element/attribute whitelist -- a misspelling
 *    is an error, equivalent to apollo.xsd's wildcard-free content model (the
 *    XSD gate runs in CI; this layer is the local backstop so that a machine
 *    without xmllint still rejects, decision #3).
 *  - Semantic layer (validateAndResolve): cross-element rules XSD cannot express
 *    (aliases/default values/partition ranges/SYNC_DB ban/inheritance DAG cycle
 *    detection -- §16.7.2: neither BigWorld nor KBEngine does this, so we must
 *    write it ourselves).
 */

#include "apollo/contract/contract_parser.hpp"

#include <pugixml.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace apollo::contract {

namespace {

// ---------------------------------------------------------------- utilities

int lineOf(const std::string& buffer, ptrdiff_t offset) {
    if (offset < 0 || offset > static_cast<ptrdiff_t>(buffer.size())) return 0;
    return static_cast<int>(std::count(buffer.begin(), buffer.begin() + offset, '\n')) + 1;
}

std::vector<std::string> splitList(std::string_view s) {
    std::vector<std::string> out;
    std::istringstream ss{std::string(s)};
    std::string tok;
    while (ss >> tok) out.push_back(tok);
    return out;
}

bool isIdentifier(const std::string& s) {
    if (s.empty() || s[0] < 'a' || s[0] > 'z') return false;
    return std::all_of(s.begin() + 1, s.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    });
}

// Entity type names are PascalCase (BW/KBE convention); in generated artifacts
// they appear only as string literals and array suffixes, never as bare enum
// members, keeping them separate from the lowercase identifiers of attr/msg/error.
bool isEntityName(const std::string& s) {
    if (s.empty() || s[0] < 'A' || s[0] > 'Z') return false;
    return std::all_of(s.begin() + 1, s.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || c == '_';
    });
}

void diag(std::vector<Issue>& issues, const std::string& file, int line,
          const std::string& path, const std::string& message) {
    issues.push_back(Issue{file, line, path, message});
}

/// An attribute whitelist entry
struct AttrSpec {
    const char* name;
    bool required;
};

/// Element whitelist: attribute set + child element set. strictWalk uses this to reject any unknown spelling.
struct ElemSpec {
    const char* name;
    std::initializer_list<AttrSpec> attrs;
    std::initializer_list<const char*> children;
};

/// Strict structural walk: reports unknown elements/attributes and missing required attributes.
void strictWalk(pugi::xml_node node, const ElemSpec& spec, const std::string& file,
                const std::string& buffer, const std::string& path,
                std::vector<Issue>& issues) {
    int line = lineOf(buffer, node.offset_debug());

    // Attribute whitelist
    std::map<std::string, pugi::xml_attribute> seen;
    for (pugi::xml_attribute a : node.attributes()) {
        std::string an = a.name();
        if (an == "xmlns" || an.rfind("xmlns:", 0) == 0) continue;  // namespace declarations are allowed
        bool known = false;
        for (const auto& as : spec.attrs) {
            if (an == as.name) { known = true; break; }
        }
        if (!known) {
            diag(issues, file, line, path,
                 "未知属性 '" + an + "'（<" + spec.name + "> 不允许；若为持久化语义 "
                 "(persist/column/table/storage/db/save/archive)：契约禁止存储字段，"
                 "落库声明属服务端私有 storage.xml——决策 #5）");
        }
        seen[an] = a;
    }
    for (const auto& as : spec.attrs) {
        if (as.required && !seen.count(as.name)) {
            diag(issues, file, line, path,
                 std::string("缺少必填属性 '") + as.name + "'（元素 <" + spec.name + ">）");
        }
    }

    // Child element whitelist
    for (pugi::xml_node c : node.children()) {
        if (c.type() != pugi::node_element) continue;
        std::string cn = c.name();
        bool known = false;
        for (const char* allowed : spec.children) {
            if (cn == allowed) { known = true; break; }
        }
        if (!known) {
            int cline = lineOf(buffer, c.offset_debug());
            diag(issues, file, cline, path + "/" + cn,
                 "未知元素 <" + cn + ">（<" + spec.name + "> 只允许白名单子元素——"
                 "错拼不静默缺省，决策 #3）");
        }
    }
}

std::optional<std::string> attrValue(pugi::xml_node n, const char* name) {
    pugi::xml_attribute a = n.attribute(name);
    if (a.empty()) return std::nullopt;
    return std::string(a.value());
}

bool parseUint16(const std::string& s, uint16_t& out) {
    uint32_t v = 0;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc() || p != s.data() + s.size() || v > 0xFFFF) return false;
    out = static_cast<uint16_t>(v);
    return true;
}

bool parseInt32(const std::string& s, int32_t& out) {
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
    return ec == std::errc() && p == s.data() + s.size();
}

// ------------------------------------------------------------- enum tables

const std::unordered_map<std::string, uint8_t>& syncTokenMap() {
    static const std::unordered_map<std::string, uint8_t> m = {
        {"APPR", kSyncAppr},   {"PROP", kSyncProp},   {"SELF", kSyncSelf},
        {"TEAM", kSyncTeam},   {"GUILD", kSyncGuild}, {"WORLD", kSyncWorld},
        {"IMMEDIATE", kSyncImmediate},
    };
    return m;
}

const std::unordered_set<std::string>& channelSet() {
    static const std::unordered_set<std::string> s = {
        "movement", "attributes", "events", "control"};
    return s;
}

const std::unordered_set<std::string>& predictSet() {
    static const std::unordered_set<std::string> s = {
        "none", "client_predicted", "server_authoritative"};
    return s;
}

const std::unordered_map<std::string, WireType>& primitiveMap() {
    static const std::unordered_map<std::string, WireType> m = {
        {"bool", WireType::Bool},     {"int32", WireType::Int32},
        {"int64", WireType::Int64},   {"float", WireType::Float},
        {"double", WireType::Double}, {"string", WireType::String},
        {"bytes", WireType::Bytes},   {"string[]", WireType::StringList},
        {"int64[]", WireType::Int64List},
    };
    return m;
}

// ------------------------------------------------------------ per-file impl

struct FileParse {
    Contract contract;  // partially filled
    std::vector<Issue> issues;
    std::string buffer;
};

void parseAttrsDoc(pugi::xml_node root, FileParse& fp, const std::string& file);
void parseMessagesDoc(pugi::xml_node root, FileParse& fp, const std::string& file);
void parseEntitiesDoc(pugi::xml_node root, FileParse& fp, const std::string& file);
void parseErrorsDoc(pugi::xml_node root, FileParse& fp, const std::string& file);

FileParse loadDoc(std::string_view xml, const std::string& file, const char* expectedRoot) {
    FileParse fp;
    fp.buffer = std::string(xml);
    pugi::xml_document doc;
    pugi::xml_parse_result res = doc.load_string(fp.buffer.c_str(), pugi::parse_default);
    if (!res) {
        diag(fp.issues, file, lineOf(fp.buffer, res.offset), "/",
             std::string("XML 语法错误: ") + res.description());
        return fp;
    }
    pugi::xml_node root = doc.document_element();
    if (!root) {
        diag(fp.issues, file, 1, "/", "缺少根元素");
        return fp;
    }
    std::string rootName = root.name();
    if (rootName != expectedRoot) {
        diag(fp.issues, file, lineOf(fp.buffer, root.offset_debug()), "/" + rootName,
             std::string("根元素不匹配：期望 <") + expectedRoot + ">，实得 <" + rootName + ">");
        return fp;
    }
    if (rootName == "attrs") parseAttrsDoc(root, fp, file);
    else if (rootName == "messages") parseMessagesDoc(root, fp, file);
    else if (rootName == "entities") parseEntitiesDoc(root, fp, file);
    else parseErrorsDoc(root, fp, file);
    return fp;
}

void parseAttrsDoc(pugi::xml_node root, FileParse& fp, const std::string& file) {
    const ElemSpec rootSpec{"attrs", {{"version", true}}, {"alias", "attr"}};
    const ElemSpec aliasSpec{"alias", {{"name", true}, {"type", true}, {"desc", false}}, {}};
    const ElemSpec attrSpec{
        "attr",
        {{"id", true}, {"name", true}, {"type", true}, {"sync", false}, {"channel", false},
         {"predict", false}, {"default", false}, {"desc", false},
         {"slice_count", false}, {"slice_type", false}},
        {}};

    strictWalk(root, rootSpec, file, fp.buffer, "/attrs", fp.issues);
    if (auto v = attrValue(root, "version")) {
        if (!parseUint16(*v, fp.contract.version)) {
            diag(fp.issues, file, 1, "/attrs", "version 必须是 0-65535 整数: '" + *v + "'");
        }
    }

    for (pugi::xml_node n : root.children()) {
        if (n.type() != pugi::node_element) continue;
        std::string cn = n.name();
        int line = lineOf(fp.buffer, n.offset_debug());
        if (cn == "alias") {
            strictWalk(n, aliasSpec, file, fp.buffer, "/attrs/alias", fp.issues);
            TypeAlias alias;
            alias.name = attrValue(n, "name").value_or("");
            alias.underlying = attrValue(n, "type").value_or("");
            alias.desc = attrValue(n, "desc").value_or("");
            if (!alias.name.empty() && !isIdentifier(alias.name)) {
                diag(fp.issues, file, line, "/attrs/alias",
                     "alias name 必须匹配 [a-z][a-z0-9_]*: '" + alias.name + "'");
            }
            fp.contract.aliases.push_back(std::move(alias));
        } else if (cn == "attr") {
            std::string path = "/attrs/attr";
            if (auto nm = attrValue(n, "name")) path += "[@name='" + *nm + "']";
            strictWalk(n, attrSpec, file, fp.buffer, path, fp.issues);
            AttrDef def;
            def.sourceFile = file;
            std::string ids = attrValue(n, "id").value_or("");
            if (!parseUint16(ids, def.id)) {
                diag(fp.issues, file, line, path, "id 必须是 0-65535 整数: '" + ids + "'");
            }
            def.name = attrValue(n, "name").value_or("");
            if (!def.name.empty() && !isIdentifier(def.name)) {
                diag(fp.issues, file, line, path,
                     "attr name 必须匹配 [a-z][a-z0-9_]*: '" + def.name + "'");
            }
            def.typeName = attrValue(n, "type").value_or("");
            if (auto sy = attrValue(n, "sync")) {
                uint8_t mask = 0;
                for (const auto& tok : splitList(*sy)) {
                    if (tok == "DB" || tok == "SYNC_DB") {
                        diag(fp.issues, file, line, path,
                             "sync 含 'DB'——存储语义禁止进契约（SYNC_DB 0x04 属 storage.xml，"
                             "决策 #5：def 只答线上怎么传，落库归 storage.xml）");
                        continue;
                    }
                    auto it = syncTokenMap().find(tok);
                    if (it == syncTokenMap().end()) {
                        diag(fp.issues, file, line, path,
                             "sync 非法 token '" + tok +
                                 "'（合法：APPR PROP SELF TEAM GUILD WORLD IMMEDIATE）");
                        continue;
                    }
                    mask |= it->second;
                }
                def.syncMask = mask;
            }
            if (auto ch = attrValue(n, "channel")) {
                if (!channelSet().count(*ch)) {
                    diag(fp.issues, file, line, path,
                         "channel 非法值 '" + *ch +
                             "'（合法：movement attributes events control）");
                }
                def.channel = *ch;
            }
            if (auto pr = attrValue(n, "predict")) {
                def.predict = splitList(*pr);
                for (const auto& tok : def.predict) {
                    if (!predictSet().count(tok)) {
                        diag(fp.issues, file, line, path,
                             "predict 非法 token '" + tok +
                                 "'（合法：none client_predicted server_authoritative）");
                    }
                }
            }
            def.defaultValue = attrValue(n, "default").value_or("");
            def.desc = attrValue(n, "desc").value_or("");
            // Slice container declaration surface (attribute-sync §2.2 batch 10):
            // an explicit 0 is rejected -- 0 = not a container is indistinguishable
            // from omission, so semantic validation judges by paired declarations.
            if (auto sc = attrValue(n, "slice_count")) {
                uint16_t v = 0;
                if (!parseUint16(*sc, v) || v == 0) {
                    diag(fp.issues, file, line, path,
                         "slice_count 必须 >= 1（非容器省略该属性即可）: '" + *sc + "'");
                } else {
                    def.sliceCount = v;
                }
            }
            def.sliceType = attrValue(n, "slice_type").value_or("");
            fp.contract.attrs.push_back(std::move(def));
        }
    }
}

void parseMessagesDoc(pugi::xml_node root, FileParse& fp, const std::string& file) {
    const ElemSpec rootSpec{"messages", {{"version", true}}, {"msg"}};
    const ElemSpec msgSpec{
        "msg",
        {{"id", true}, {"name", true}, {"dir", true}, {"channel", true}, {"domain", true},
         {"binding", false}, {"desc", false}},
        {"field"}};
    const ElemSpec fieldSpec{"field", {{"name", true}, {"type", true}, {"desc", false}}, {}};

    strictWalk(root, rootSpec, file, fp.buffer, "/messages", fp.issues);
    if (auto v = attrValue(root, "version")) {
        if (!parseUint16(*v, fp.contract.version)) {
            diag(fp.issues, file, 1, "/messages",
                 "version 必须是 0-65535 整数: '" + *v + "'");
        }
    }

    for (pugi::xml_node n : root.children()) {
        if (n.type() != pugi::node_element || std::string(n.name()) != "msg") continue;
        int line = lineOf(fp.buffer, n.offset_debug());
        std::string path = "/messages/msg";
        if (auto nm = attrValue(n, "name")) path += "[@name='" + *nm + "']";
        strictWalk(n, msgSpec, file, fp.buffer, path, fp.issues);

        MsgDef def;
        def.sourceFile = file;
        std::string ids = attrValue(n, "id").value_or("");
        if (!parseUint16(ids, def.id)) {
            diag(fp.issues, file, line, path, "id 必须是 0-65535 整数: '" + ids + "'");
        }
        def.name = attrValue(n, "name").value_or("");
        if (!def.name.empty() && !isIdentifier(def.name)) {
            diag(fp.issues, file, line, path,
                 "msg name 必须匹配 [a-z][a-z0-9_]*: '" + def.name + "'");
        }
        std::string dir = attrValue(n, "dir").value_or("");
        if (dir == "C2S") def.dir = Direction::C2S;
        else if (dir == "S2C") def.dir = Direction::S2C;
        else if (dir == "P2P") def.dir = Direction::P2P;
        else {
            diag(fp.issues, file, line, path,
                 "dir 非法值 '" + dir + "'（合法：C2S S2C P2P）");
        }
        def.channel = attrValue(n, "channel").value_or("");
        if (!def.channel.empty() && !channelSet().count(def.channel)) {
            diag(fp.issues, file, line, path,
                 "channel 非法值 '" + def.channel +
                     "'（合法：movement attributes events control）");
        }
        // Domain (sdk-contract §11.3: required -- a single-valued declaration; the range constraint lives in the semantic layer)
        std::string domain = attrValue(n, "domain").value_or("");
        if (domain == "client") def.domain = MsgDomain::Client;
        else if (domain == "internal") def.domain = MsgDomain::Internal;
        else {
            diag(fp.issues, file, line, path,
                 "domain 非法值 '" + domain + "'（合法：client internal——内外分域必填，"
                 "sdk-contract §11.3）");
        }
        // Binding route (§10.6 v3): defaults by channel
        // (movement/attributes/control=native, events=reflect); an explicit
        // declaration overrides the default (framework-family exceptions must be
        // vetted in review).
        if (auto bd = attrValue(n, "binding")) {
            if (*bd == "native") def.binding = MsgBinding::Native;
            else if (*bd == "reflect") def.binding = MsgBinding::Reflect;
            else {
                diag(fp.issues, file, line, path,
                     "binding 非法值 '" + *bd +
                         "'（合法：native reflect；缺省按通道：movement/attributes/"
                         "control=native，events=reflect）");
            }
        } else {
            def.binding = defaultBindingForChannel(def.channel);
        }
        def.desc = attrValue(n, "desc").value_or("");

        std::set<std::string> fieldNames;
        for (pugi::xml_node f : n.children()) {
            if (f.type() != pugi::node_element || std::string(f.name()) != "field") continue;
            strictWalk(f, fieldSpec, file, fp.buffer, path + "/field", fp.issues);
            FieldDef fd;
            fd.name = attrValue(f, "name").value_or("");
            fd.typeName = attrValue(f, "type").value_or("");
            fd.desc = attrValue(f, "desc").value_or("");
            if (!fd.name.empty() && !isIdentifier(fd.name)) {
                int fline = lineOf(fp.buffer, f.offset_debug());
                diag(fp.issues, file, fline, path + "/field",
                     "field name 必须匹配 [a-z][a-z0-9_]*: '" + fd.name + "'");
            }
            if (!fieldNames.insert(fd.name).second) {
                int fline = lineOf(fp.buffer, f.offset_debug());
                diag(fp.issues, file, fline, path + "/field[@name='" + fd.name + "']",
                     "重复字段名 '" + fd.name + "'");
            }
            def.fields.push_back(std::move(fd));
        }
        fp.contract.msgs.push_back(std::move(def));
    }
}

void parseEntitiesDoc(pugi::xml_node root, FileParse& fp, const std::string& file) {
    const ElemSpec rootSpec{"entities", {{"version", true}}, {"entity"}};
    const ElemSpec entitySpec{"entity", {{"id", true}, {"parent", false}, {"desc", false}},
                              {"attr"}};
    const ElemSpec entityAttrSpec{"attr", {{"name", true}}, {}};

    strictWalk(root, rootSpec, file, fp.buffer, "/entities", fp.issues);
    if (auto v = attrValue(root, "version")) {
        if (!parseUint16(*v, fp.contract.version)) {
            diag(fp.issues, file, 1, "/entities",
                 "version 必须是 0-65535 整数: '" + *v + "'");
        }
    }

    for (pugi::xml_node n : root.children()) {
        if (n.type() != pugi::node_element || std::string(n.name()) != "entity") continue;
        int line = lineOf(fp.buffer, n.offset_debug());
        std::string name = attrValue(n, "id").value_or("");
        std::string path = "/entities/entity[@id='" + name + "']";
        strictWalk(n, entitySpec, file, fp.buffer, path, fp.issues);
        EntityDef def;
        def.sourceFile = file;
        def.name = name;
        if (!def.name.empty() && !isEntityName(def.name)) {
            diag(fp.issues, file, line, path,
                 "entity id 必须匹配 [A-Z][A-Za-z0-9_]*（PascalCase）: '" + def.name + "'");
        }
        def.parent = attrValue(n, "parent").value_or("");
        if (!def.parent.empty() && !isEntityName(def.parent)) {
            diag(fp.issues, file, line, path,
                 "entity parent 必须匹配 [A-Z][A-Za-z0-9_]*（PascalCase）: '" + def.parent + "'");
        }
        def.desc = attrValue(n, "desc").value_or("");
        if (def.parent == def.name && !def.name.empty()) {
            diag(fp.issues, file, line, path, "entity 不能以自身为 parent（自环）");
        }
        // Own attribute declarations (the input surface for G-6 generation-time
        // expansion): name references an attrs.xml attribute name; dangling,
        // duplicate and ancestor-duplicate decisions are made in the resolveEntities
        // semantic layer (cross-file references cannot be caught by XSD's
        // single-document validation -- same layer as inheritance cycle detection).
        for (pugi::xml_node c : n.children()) {
            if (c.type() != pugi::node_element || std::string(c.name()) != "attr") continue;
            int cline = lineOf(fp.buffer, c.offset_debug());
            strictWalk(c, entityAttrSpec, file, fp.buffer, path + "/attr", fp.issues);
            def.ownAttrs.push_back(attrValue(c, "name").value_or(""));
        }
        fp.contract.entities.push_back(std::move(def));
    }
}

void parseErrorsDoc(pugi::xml_node root, FileParse& fp, const std::string& file) {
    const ElemSpec rootSpec{"errors", {{"version", true}}, {"error"}};
    const ElemSpec errorSpec{"error", {{"code", true}, {"name", true}, {"desc", false}}, {}};

    strictWalk(root, rootSpec, file, fp.buffer, "/errors", fp.issues);
    if (auto v = attrValue(root, "version")) {
        if (!parseUint16(*v, fp.contract.version)) {
            diag(fp.issues, file, 1, "/errors",
                 "version 必须是 0-65535 整数: '" + *v + "'");
        }
    }

    for (pugi::xml_node n : root.children()) {
        if (n.type() != pugi::node_element || std::string(n.name()) != "error") continue;
        int line = lineOf(fp.buffer, n.offset_debug());
        std::string name = attrValue(n, "name").value_or("");
        std::string path = "/errors/error[@name='" + name + "']";
        strictWalk(n, errorSpec, file, fp.buffer, path, fp.issues);
        ErrorDef def;
        def.sourceFile = file;
        std::string code = attrValue(n, "code").value_or("");
        if (!parseInt32(code, def.code)) {
            diag(fp.issues, file, line, path, "code 必须是 32 位整数: '" + code + "'");
        }
        def.name = name;
        if (!def.name.empty() && !isIdentifier(def.name)) {
            diag(fp.issues, file, line, path,
                 "error name 必须匹配 [a-z][a-z0-9_]*: '" + def.name + "'");
        }
        def.desc = attrValue(n, "desc").value_or("");
        fp.contract.errors.push_back(std::move(def));
    }
}

// ---------------------------------------------------- default value checks

bool defaultFitsType(const std::string& v, WireType t) {
    switch (t) {
        case WireType::Bool:
            return v == "true" || v == "false";
        case WireType::Int32: {
            int32_t dummy = 0;
            return parseInt32(v, dummy);
        }
        case WireType::Int64: {
            int64_t dummy = 0;
            auto [p, ec] = std::from_chars(v.data(), v.data() + v.size(), dummy);
            return ec == std::errc() && p == v.data() + v.size();
        }
        case WireType::Float:
        case WireType::Double: {
            if (v.empty()) return false;
            try {
                size_t pos = 0;
                (void)std::stod(v, &pos);
                return pos == v.size();
            } catch (...) {
                return false;
            }
        }
        case WireType::String:
            return true;  // any non-newline text
        case WireType::StringList:
        case WireType::Int64List: {
            if (v.empty()) return true;
            int64_t dummy = 0;
            for (const auto& item : splitList(v.empty() ? "" : v)) {
                if (t == WireType::Int64List) {
                    auto [p, ec] = std::from_chars(item.data(), item.data() + item.size(), dummy);
                    if (ec != std::errc() || p != item.data() + item.size()) return false;
                }
            }
            return true;
        }
        case WireType::Bytes:
            return false;  // bytes forbids default (no textual representation)
    }
    return false;
}

bool inAnySegment(uint16_t id) {
    for (const auto& seg : kAttrSegments) {
        if (id >= seg.lo && id <= seg.hi) return true;
    }
    return false;
}

/// Inheritance DAG: parent resolution + cycle detection + ancestor chain
/// expansion + attribute union expansion
/// (§16.7.2 flatten at generation time -- the G-6 expansion batch added the
/// attribute surface: a child entity's attribute set = own declarations ∪
/// ancestor chain, isomorphic to BW/KBE's parse-time recursive expansion; a
/// child must not redeclare an attribute the ancestors already bring --
/// inheritance already carries it).
void resolveEntities(Contract& c, std::vector<Issue>& issues) {
    std::map<std::string, size_t> byName;
    for (size_t i = 0; i < c.entities.size(); ++i) {
        if (!byName.emplace(c.entities[i].name, i).second) {
            diag(issues, c.entities[i].sourceFile, 0,
                 "/entities/entity[@id='" + c.entities[i].name + "']",
                 "重复实体名 '" + c.entities[i].name + "'");
        }
    }

    // Attribute name -> id (the reference surface comes from attrs.xml -- on the
    // single-file parse path, with no attribute table, dangling is reported;
    // entities with attribute declarations must be resolved at directory level
    // (or after merging an attribute table))
    std::map<std::string, uint16_t> attrIdByName;
    for (const auto& a : c.attrs) attrIdByName.emplace(a.name, a.id);

    // Own-declaration adjudication: dangling references + intra-entity duplicates
    std::vector<std::set<uint16_t>> ownIds(c.entities.size());
    for (size_t i = 0; i < c.entities.size(); ++i) {
        const EntityDef& e = c.entities[i];
        std::string path = "/entities/entity[@id='" + e.name + "']";
        std::set<std::string> seenOwn;
        for (const auto& an : e.ownAttrs) {
            auto it = attrIdByName.find(an);
            if (it == attrIdByName.end()) {
                diag(issues, e.sourceFile, 0, path,
                     "实体属性 '" + an + "' 不存在（引用 attrs.xml 未声明的属性名）");
                continue;
            }
            if (!seenOwn.insert(an).second) {
                diag(issues, e.sourceFile, 0, path,
                     "实体属性 '" + an + "' 在本体内重复声明");
                continue;
            }
            ownIds[i].insert(it->second);
        }
    }

    // DFS three-color cycle detection; the visited set caches ancestor chains +
    // ancestor attribute unions (memoization)
    std::vector<int> state(c.entities.size(), 0);  // 0=unvisited 1=on stack 2=done
    std::vector<std::vector<std::string>> chains(c.entities.size());
    std::vector<std::vector<uint16_t>> flats(c.entities.size());
    std::function<bool(size_t)> visit = [&](size_t i) -> bool {
        state[i] = 1;
        const std::string& parent = c.entities[i].parent;
        const std::vector<uint16_t>* parentFlat = nullptr;
        if (!parent.empty()) {
            auto it = byName.find(parent);
            if (it == byName.end()) {
                diag(issues, c.entities[i].sourceFile, 0,
                     "/entities/entity[@id='" + c.entities[i].name + "']",
                     "parent '" + parent + "' 不存在（悬垂引用，xs:keyref 同拦）");
            } else if (state[it->second] == 1) {
                diag(issues, c.entities[i].sourceFile, 0,
                     "/entities/entity[@id='" + c.entities[i].name + "']",
                     "继承环：'" + c.entities[i].name + "' → '" + parent + "'（§16.7.2 环检测）");
            } else if (state[it->second] == 0) {
                if (!visit(it->second)) {
                    // The cycle was already reported downstream; this chain is
                    // incomplete but we continue
                }
            }
            if (it != byName.end() && state[it->second] == 2) {
                chains[i] = chains[it->second];
                chains[i].push_back(parent);
                parentFlat = &flats[it->second];
            }
        }
        // A child declaration duplicating the ancestor union is an error
        // (inheritance already brings it -- redeclaration only creates a drift surface)
        if (parentFlat != nullptr) {
            for (const auto& an : c.entities[i].ownAttrs) {
                auto idIt = attrIdByName.find(an);
                if (idIt == attrIdByName.end()) continue;  // dangling already named above
                if (std::find(parentFlat->begin(), parentFlat->end(), idIt->second) !=
                    parentFlat->end()) {
                    diag(issues, c.entities[i].sourceFile, 0,
                         "/entities/entity[@id='" + c.entities[i].name + "']",
                         "实体属性 '" + an + "' 与祖先 '" + parent + "' 已带属性重复"
                         "（继承自动展开——删除子声明或换属性）");
                }
            }
        }
        // Expanded union: ancestor union ∪ own, ascending by id (ownIds is a set,
        // so it is naturally ordered)
        flats[i] = parentFlat ? *parentFlat : std::vector<uint16_t>{};
        flats[i].insert(flats[i].end(), ownIds[i].begin(), ownIds[i].end());
        std::sort(flats[i].begin(), flats[i].end());
        flats[i].erase(std::unique(flats[i].begin(), flats[i].end()), flats[i].end());
        state[i] = 2;
        return true;
    };
    for (size_t i = 0; i < c.entities.size(); ++i) {
        if (state[i] == 0) visit(i);
    }
    for (size_t i = 0; i < c.entities.size(); ++i) {
        c.entities[i].ancestors = chains[i];
        c.entities[i].flattenedAttrs = flats[i];
    }
}

}  // namespace

// ------------------------------------------------------------ public API

ParseResult parseAttrsXml(std::string_view xml, const std::string& file) {
    FileParse fp = loadDoc(xml, file, "attrs");
    ParseResult r;
    r.contract = std::move(fp.contract);
    r.issues = std::move(fp.issues);
    return r;
}

ParseResult parseMessagesXml(std::string_view xml, const std::string& file) {
    FileParse fp = loadDoc(xml, file, "messages");
    ParseResult r;
    r.contract = std::move(fp.contract);
    r.issues = std::move(fp.issues);
    return r;
}

ParseResult parseEntitiesXml(std::string_view xml, const std::string& file) {
    FileParse fp = loadDoc(xml, file, "entities");
    ParseResult r;
    r.contract = std::move(fp.contract);
    r.issues = std::move(fp.issues);
    return r;
}

ParseResult parseErrorsXml(std::string_view xml, const std::string& file) {
    FileParse fp = loadDoc(xml, file, "errors");
    ParseResult r;
    r.contract = std::move(fp.contract);
    r.issues = std::move(fp.issues);
    return r;
}

uint16_t parseVersionFile(std::string_view text, std::vector<Issue>& issues,
                          const std::string& fileName) {
    std::istringstream ss{std::string(text)};
    std::string token;
    ss >> token;
    if (token.empty()) {
        diag(issues, fileName, 1, "/version", "version 文件为空（期望一行数字）");
        return 0;
    }
    uint16_t v = 0;
    if (!parseUint16(token, v)) {
        diag(issues, fileName, 1, "/version", "version 必须是 0-65535 整数: '" + token + "'");
        return 0;
    }
    std::string extra;
    if (ss >> extra) {
        diag(issues, fileName, 1, "/version", "version 文件含多余内容: '" + extra + "'");
    }
    return v;
}

Contract validateAndResolve(Contract c, std::vector<Issue>& issues) {
    // ---- Aliases: unique, no shadowing of primitives, underlying must be a primitive ----
    std::map<std::string, WireType> typeTable;
    for (const auto& [name, wt] : primitiveMap()) typeTable.emplace(name, wt);
    std::set<std::string> seenAlias;
    for (const auto& alias : c.aliases) {
        if (!seenAlias.insert(alias.name).second) {
            diag(issues, "attrs.xml", 0, "/attrs/alias[@name='" + alias.name + "']",
                 "重复别名 '" + alias.name + "'");
            continue;
        }
        if (primitiveMap().count(alias.name)) {
            diag(issues, "attrs.xml", 0, "/attrs/alias[@name='" + alias.name + "']",
                 "别名不得遮蔽基元类型名 '" + alias.name + "'");
            continue;
        }
        auto it = primitiveMap().find(alias.underlying);
        if (it == primitiveMap().end()) {
            diag(issues, "attrs.xml", 0, "/attrs/alias[@name='" + alias.name + "']",
                 "别名 underlying 必须是基元（不允许别名套别名）: '" + alias.underlying + "'");
            continue;
        }
        typeTable[alias.name] = it->second;
    }

    // ---- Attributes: unique id/name, partition ranges, type resolution, default
    // value, sync/predict combinations ----
    std::set<uint16_t> seenIds;
    std::set<std::string> seenNames;
    for (auto& a : c.attrs) {
        std::string path = "/attrs/attr[@name='" + a.name + "']";
        if (!seenIds.insert(a.id).second) {
            diag(issues, a.sourceFile, 0, path,
                 "重复 attr id " + std::to_string(a.id) + "（xs:key 同拦——C-35 分段冲突无法入库）");
        }
        if (!seenNames.insert(a.name).second) {
            diag(issues, a.sourceFile, 0, path, "重复 attr name '" + a.name + "'");
        }
        if (!inAnySegment(a.id)) {
            diag(issues, a.sourceFile, 0, path,
                 "attr id " + std::to_string(a.id) + " 不在任何分段（docs/05 §6.1：1-899 按类分段）");
        }
        auto it = typeTable.find(a.typeName);
        if (it == typeTable.end()) {
            diag(issues, a.sourceFile, 0, path,
                 "未知类型 '" + a.typeName + "'（基元或 attrs.xml 已声明别名）");
        } else {
            a.type = it->second;
        }
        if (!a.defaultValue.empty()) {
            if (it != typeTable.end() && !defaultFitsType(a.defaultValue, it->second)) {
                diag(issues, a.sourceFile, 0, path,
                     "default '" + a.defaultValue + "' 与类型 '" + a.typeName + "' 不符");
            }
        }
        // Slice container declaration surface: paired declarations + resolvable
        // element type (the container type = length-slot semantics, while the
        // element type is declared separately -- attribute-sync §2.2)
        if ((a.sliceCount != 0) != !a.sliceType.empty()) {
            diag(issues, a.sourceFile, 0, path, "slice_count 与 slice_type 必须成对声明");
        } else if (a.sliceCount != 0 && typeTable.find(a.sliceType) == typeTable.end()) {
            diag(issues, a.sourceFile, 0, path,
                 "slice_type 必须是基元或已声明别名: '" + a.sliceType + "'");
        }
        bool hasNone = false, hasOther = false;
        for (const auto& tok : a.predict) {
            if (tok == "none") hasNone = true;
            else if (tok != "none") hasOther = true;
        }
        if (hasNone && hasOther) {
            diag(issues, a.sourceFile, 0, path, "predict 不允许 none 与其它权限位并存");
        }
        if (!hasNone && a.predict.empty() == false && a.syncMask == kSyncNone) {
            diag(issues, a.sourceFile, 0, path,
                 "predict 属性必须可同步（sync 为空 = SYNC_NONE，预测无从生效）");
        }
    }

    // ---- Messages: unique id/name, domain partition ranges (§11.3 ①), field type
    // resolution (including the cross-domain ban ④)----
    std::set<uint16_t> seenMsgIds;
    std::set<std::string> seenMsgNames;
    std::map<std::string, MsgDomain> msgDomainByName;
    for (const auto& m : c.msgs) msgDomainByName.emplace(m.name, m.domain);
    for (auto& m : c.msgs) {
        std::string path = "/messages/msg[@name='" + m.name + "']";
        if (!seenMsgIds.insert(m.id).second) {
            diag(issues, m.sourceFile, 0, path, "重复 msg id " + std::to_string(m.id));
        }
        if (!seenMsgNames.insert(m.name).second) {
            diag(issues, m.sourceFile, 0, path, "重复 msg name '" + m.name + "'");
        }
        const MsgSegment& seg =
            kMsgSegments[m.domain == MsgDomain::Client ? 0 : 1];
        if (m.id < seg.lo || m.id > seg.hi) {
            diag(issues, m.sourceFile, 0, path,
                 "msg id " + std::to_string(m.id) + " 超出 " + msgDomainToString(m.domain) +
                     " 域分段（" + std::to_string(seg.lo) + "-" + std::to_string(seg.hi) +
                     "；client/internal 段内自由增删、互不推动排布——sdk-contract §11.3，"
                     "XSD 表达不了跨属性规则故落本层）");
        }
        for (auto& f : m.fields) {
            auto it = typeTable.find(f.typeName);
            if (it == typeTable.end()) {
                // Early form of the cross-domain reference ban (§11.3 ④): nested
                // message types open only in P2+; for now referencing another msg
                // name is an "unknown type". A client-domain reference to an
                // internal-domain message name gets a dedicated diagnostic -- the
                // ban is enforced in the validator rather than left to reviewer
                // vigilance.
                auto ref = msgDomainByName.find(f.typeName);
                if (ref != msgDomainByName.end() && ref->second == MsgDomain::Internal &&
                    m.domain == MsgDomain::Client) {
                    diag(issues, m.sourceFile, 0, path + "/field[@name='" + f.name + "']",
                         "跨域引用禁令：client 域消息 '" + m.name + "' 不得引用 internal 域 '" +
                             f.typeName + "'（sdk-contract §11.3 ④）");
                } else {
                    diag(issues, m.sourceFile, 0, path + "/field[@name='" + f.name + "']",
                         "未知类型 '" + f.typeName + "'");
                }
            } else {
                f.type = it->second;
            }
        }
    }

    // ---- Error codes: unique + partitioned (docs/19 §4.3: 0 success / 1000-1999
    // client / 2000+ server)----
    std::set<int32_t> seenCodes;
    std::set<std::string> seenErrNames;
    for (const auto& e : c.errors) {
        std::string path = "/errors/error[@name='" + e.name + "']";
        if (!seenCodes.insert(e.code).second) {
            diag(issues, e.sourceFile, 0, path,
                 "重复错误码 " + std::to_string(e.code) + "（xs:key 同拦）");
        }
        if (!seenErrNames.insert(e.name).second) {
            diag(issues, e.sourceFile, 0, path, "重复错误名 '" + e.name + "'");
        }
        if (e.code != 0 && (e.code < 1000 || e.code > 2999)) {
            diag(issues, e.sourceFile, 0, path,
                 "错误码 " + std::to_string(e.code) +
                     " 超出分区（0 成功 / 1000-1999 客户端 / 2000-2999 服务器，docs/19 §4.3）");
        }
    }

    // ---- Entities: dangling refs / cycles / ancestor chains ----
    resolveEntities(c, issues);

    // ---- Canonical sorting (a prerequisite for deterministic generated output)----
    std::sort(c.aliases.begin(), c.aliases.end(),
              [](const TypeAlias& a, const TypeAlias& b) { return a.name < b.name; });
    std::sort(c.attrs.begin(), c.attrs.end(),
              [](const AttrDef& a, const AttrDef& b) { return a.id < b.id; });
    std::sort(c.msgs.begin(), c.msgs.end(),
              [](const MsgDef& a, const MsgDef& b) { return a.id < b.id; });
    std::sort(c.entities.begin(), c.entities.end(),
              [](const EntityDef& a, const EntityDef& b) { return a.name < b.name; });
    std::sort(c.errors.begin(), c.errors.end(),
              [](const ErrorDef& a, const ErrorDef& b) { return a.code < b.code; });
    return c;
}

// ------------------------------------------------------------ include aggregation (§11.4)

namespace {

/// Expand <include href="..."/> among the root's direct children in place: the
/// children of the included file's root element are copied to the include
/// position (depth-first -- the included file's own includes are expanded first).
/// include is recognized only among root direct children; deeper <include>
/// nodes are not expanded here and are blocked by the strictWalk whitelist (in
/// line with the XSD terms: XSD pins include to the start of the root's children,
/// and the parser layer is no more permissive about position than XSD).
void expandInto(pugi::xml_node root, const char* rootName, const std::string& rootVersion,
                const std::string& file, const std::string& buf, std::vector<Issue>& issues,
                std::vector<std::string>& stack, bool& modified) {
    for (pugi::xml_node child = root.first_child(); child;) {
        pugi::xml_node next = child.next_sibling();  // take next before removal: drop destroys child
        if (child.type() != pugi::node_element || std::strcmp(child.name(), "include") != 0) {
            child = next;
            continue;
        }

        int line = lineOf(buf, child.offset_debug());
        std::string here = "/" + std::string(rootName) + "/include";
        for (pugi::xml_attribute a : child.attributes()) {
            if (std::strcmp(a.name(), "href") != 0) {
                diag(issues, file, line, here,
                     std::string("include 未知属性 '") + a.name() + "'");
            }
        }
        for (pugi::xml_node ic = child.first_child(); ic; ic = ic.next_sibling()) {
            if (ic.type() == pugi::node_element) {
                diag(issues, file, line, here, "include 不得携带子元素");
                break;
            }
        }
        std::string href = child.attribute("href").as_string();
        auto drop = [&]() {
            root.remove_child(child);
            modified = true;
        };
        if (href.empty()) {
            diag(issues, file, line, here, "include 缺少必填属性 'href'");
            drop();
            child = next;
            continue;
        }
        std::filesystem::path target =
            (std::filesystem::path(file).parent_path() / href).lexically_normal();
        std::string targetStr = target.string();
        if (std::find(stack.begin(), stack.end(), targetStr) != stack.end()) {
            diag(issues, file, line, here, "include 环：" + targetStr);
            drop();
            child = next;
            continue;
        }
        std::ifstream in{targetStr, std::ios::binary};
        std::string content;
        if (in) {
            std::ostringstream ss;
            ss << in.rdbuf();
            content = ss.str();
        }
        pugi::xml_document frag;
        bool parsed = false;
        if (in) parsed = static_cast<bool>(frag.load_string(content.c_str()));
        if (!parsed) {
            diag(issues, file, line, here, "无法读取/解析 include 文件：" + targetStr);
            drop();
            child = next;
            continue;
        }
        pugi::xml_node froot = frag.document_element();
        if (!froot || std::strcmp(froot.name(), rootName) != 0) {
            diag(issues, file, line, here,
                 "include 根元素不匹配：期望 <" + std::string(rootName) + ">，实际 <" +
                     (froot ? froot.name() : "(空)") + ">（" + targetStr + "）");
            drop();
            child = next;
            continue;
        }
        std::string fver = froot.attribute("version").as_string();
        if (fver != rootVersion) {
            diag(issues, file, line, here,
                 "include version 不一致：" + targetStr + " version=\"" + fver +
                     "\"，引用方 version=\"" + rootVersion + "\"");
            drop();
            child = next;
            continue;
        }
        stack.push_back(targetStr);
        expandInto(froot, rootName, rootVersion, targetStr, content, issues, stack, modified);
        stack.pop_back();
        // Move element children only (comments/formatting whitespace do not enter
        // the aggregate tree -- only elements carry semantics)
        for (pugi::xml_node fc = froot.first_child(); fc; fc = fc.next_sibling()) {
            if (fc.type() != pugi::node_element) continue;
            root.insert_copy_before(fc, child);
        }
        drop();
        child = next;
    }
}

}  // namespace

std::string expandIncludes(const std::string& xml, const std::string& filePath,
                           std::vector<Issue>& issues) {
    pugi::xml_document doc;
    pugi::xml_parse_result pr = doc.load_string(xml.c_str());
    if (!pr) return xml;  // structural errors are diagnosed later by parseXxxXml (no duplicate reporting here)
    pugi::xml_node root = doc.document_element();
    if (!root) return xml;
    bool modified = false;
    std::vector<std::string> stack{
        std::filesystem::path(filePath).lexically_normal().string()};
    expandInto(root, root.name(), root.attribute("version").as_string(), filePath, xml,
              issues, stack, modified);
    if (!modified) return xml;  // no include: return the original text so line-number diagnostics are unaffected by reformatting
    std::ostringstream os;
    doc.save(os, "  ", pugi::format_default, pugi::encoding_utf8);
    return os.str();
}

ParseResult parseContractDirectory(const std::string& dir) {
    ParseResult r;
    r.contract.sourceDir = dir;

    auto readFile = [&](const char* name) -> std::optional<std::string> {
        std::string path = dir + "/" + name;
        std::ifstream in{path, std::ios::binary};
        if (!in) {
            diag(r.issues, path, 0, "/", "无法读取契约文件");
            return std::nullopt;
        }
        std::ostringstream ss;
        ss << in.rdbuf();
        return ss.str();
    };

    Contract& c = r.contract;
    if (auto text = readFile("version")) {
        c.version = parseVersionFile(*text, r.issues, dir + "/version");
    }

    if (auto text = readFile("attrs.xml")) {
        std::string expanded = expandIncludes(*text, dir + "/attrs.xml", r.issues);
        ParseResult p = parseAttrsXml(expanded, dir + "/attrs.xml");
        r.issues.insert(r.issues.end(), p.issues.begin(), p.issues.end());
        c.aliases = std::move(p.contract.aliases);
        c.attrs = std::move(p.contract.attrs);
        if (p.contract.version != 0 && p.contract.version != c.version) {
            diag(r.issues, dir + "/attrs.xml", 1, "/attrs",
                 "attrs.xml version=" + std::to_string(p.contract.version) +
                     " 与 version 文件 " + std::to_string(c.version) + " 不一致");
        }
    }
    if (auto text = readFile("messages.xml")) {
        std::string expanded = expandIncludes(*text, dir + "/messages.xml", r.issues);
        ParseResult p = parseMessagesXml(expanded, dir + "/messages.xml");
        r.issues.insert(r.issues.end(), p.issues.begin(), p.issues.end());
        c.msgs = std::move(p.contract.msgs);
        if (p.contract.version != 0 && p.contract.version != c.version) {
            diag(r.issues, dir + "/messages.xml", 1, "/messages",
                 "messages.xml version 与 version 文件不一致");
        }
    }
    if (auto text = readFile("entities.xml")) {
        std::string expanded = expandIncludes(*text, dir + "/entities.xml", r.issues);
        ParseResult p = parseEntitiesXml(expanded, dir + "/entities.xml");
        r.issues.insert(r.issues.end(), p.issues.begin(), p.issues.end());
        c.entities = std::move(p.contract.entities);
        if (p.contract.version != 0 && p.contract.version != c.version) {
            diag(r.issues, dir + "/entities.xml", 1, "/entities",
                 "entities.xml version 与 version 文件不一致");
        }
    }
    if (auto text = readFile("errors.xml")) {
        std::string expanded = expandIncludes(*text, dir + "/errors.xml", r.issues);
        ParseResult p = parseErrorsXml(expanded, dir + "/errors.xml");
        r.issues.insert(r.issues.end(), p.issues.begin(), p.issues.end());
        c.errors = std::move(p.contract.errors);
        if (p.contract.version != 0 && p.contract.version != c.version) {
            diag(r.issues, dir + "/errors.xml", 1, "/errors",
                 "errors.xml version 与 version 文件不一致");
        }
    }

    r.contract = validateAndResolve(std::move(c), r.issues);
    return r;
}

// ------------------------------------------------------------ Issue/ParseResult

std::string Issue::toString() const {
    std::ostringstream os;
    os << file << ":" << line << ": " << path << ": " << message;
    return os.str();
}

// The current funnel has no warning level: every Issue is an error (fail-fast
// aggregation). When warnings are introduced later, add a severity field and
// filter on it here.
size_t ParseResult::errorCount() const { return issues.size(); }

std::string ParseResult::report() const {
    std::ostringstream os;
    for (const auto& i : issues) os << i.toString() << "\n";
    return os.str();
}

}  // namespace apollo::contract
