/**
 * @file test_contract.cpp
 * @brief Contract parsing/validation/generation tests (docs/36 first-batch task 5).
 *
 * Coverage:
 *  - Parser-equivalent implementations of the XSD error cases: misspelled
 *    tag/attribute, duplicate keys, invalid enums, dangling parent (xs:keyref),
 *    SYNC_DB rejection (decision #5)
 *  - Semantic rules: ID partitions, default value types, aliases, inheritance
 *    cycles, error code partitions
 *  - Aggregated diagnostics (never stop at the first error)
 *  - Parse round-trip + canonical serialization fixed point
 *  - schema_hash: SHA-256 known vectors + layout invariance + semantic sensitivity
 *  - Inheritance matrix (ancestor chain expansion)
 *  - The in-repo contract directory (sdks/contract) must pass with zero errors
 */

#include "apollo/contract/contract_hash.hpp"
#include "apollo/contract/contract_parser.hpp"
#include "apollo/contract/contract_writer.hpp"

#include <algorithm>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

using namespace apollo::contract;

namespace {

int g_failures = 0;

#define CHECK(cond, msg)                                                        \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::cerr << "FAIL: " << msg << " (" << __FILE__ << ":" << __LINE__ \
                      << ")\n";                                                 \
            ++g_failures;                                                       \
        }                                                                       \
    } while (0)

size_t issuesContaining(const ParseResult& r, const std::string& needle) {
    size_t n = 0;
    for (const auto& i : r.issues) {
        if (i.toString().find(needle) != std::string::npos) ++n;
    }
    return n;
}

ParseResult parseExpectingError(const std::string& xml, const std::string& file,
                                const std::string& needle) {
    // Dispatch by root element to the matching single-file parser (structural-layer errors must come from the correct root validation)
    ParseResult r = xml.find("<messages") != std::string::npos
                        ? parseMessagesXml(xml, file)
                        : parseAttrsXml(xml, file);
    CHECK(r.errorCount() > 0, std::string("期望报错: ") + needle);
    CHECK(issuesContaining(r, needle) > 0,
          "错误信息应包含 \"" + needle + "\"，实际:\n" + r.report());
    return r;
}

/// Single-file parsing + full semantic validation (four-layer funnel: structural
/// layer (wrapper) + semantic layer ②). Semantic assertions (duplicate keys /
/// partitions / aliases / defaults / inheritance / error partitions) must all go
/// through here -- parseAttrsXml does only the structural layer; cross-element
/// rules by design stay in validateAndResolve.
ParseResult parseAttrsFull(const std::string& xml, const std::string& file = "attrs.xml") {
    ParseResult r = parseAttrsXml(xml, file);
    r.contract = validateAndResolve(std::move(r.contract), r.issues);
    return r;
}

ParseResult parseMessagesFull(const std::string& xml, const std::string& file = "messages.xml") {
    ParseResult r = parseMessagesXml(xml, file);
    r.contract = validateAndResolve(std::move(r.contract), r.issues);
    return r;
}

ParseResult parseEntitiesFull(const std::string& xml, const std::string& file = "entities.xml") {
    ParseResult r = parseEntitiesXml(xml, file);
    r.contract = validateAndResolve(std::move(r.contract), r.issues);
    return r;
}

ParseResult parseErrorsFull(const std::string& xml, const std::string& file = "errors.xml") {
    ParseResult r = parseErrorsXml(xml, file);
    r.contract = validateAndResolve(std::move(r.contract), r.issues);
    return r;
}

ParseResult expectSemanticError(const std::string& xml, const std::string& needle) {
    ParseResult r = parseAttrsFull(xml);
    CHECK(r.errorCount() > 0, std::string("期望语义报错: ") + needle);
    CHECK(issuesContaining(r, needle) > 0,
          "语义错误应包含 \"" + needle + "\"，实际:\n" + r.report());
    return r;
}

std::string readFileOrEmpty(const std::string& path) {
    std::ifstream in{path, std::ios::binary};
    if (!in) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// ------------------------------------------------------------------ structural layer

void testMisspelledElementRejected() {
    // Misspelled tags must be an error (decision #3: contrast with KBE/BW's
    // parse-without-validation silent defaults)
    parseExpectingError(
        R"(<?xml version="1.0"?><attrs version="1">
<atr id="1" name="hp" type="int64"/>
</attrs>)",
        "attrs.xml", "未知元素");
}

void testMisspelledAttributeRejected() {
    // Persistence vocabulary (persist) is not in the whitelist -- structurally it cannot enter the contract (decision #5)
    ParseResult r = parseExpectingError(
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="1" name="hp" type="int64" persist="true"/>
</attrs>)",
        "attrs.xml", "未知属性");
    CHECK(issuesContaining(r, "persist") > 0, "错误信息应点名 persist");
}

void testPersistElementChildRejected() {
    parseExpectingError(
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="1" name="hp" type="int64"><persist column="c_hp"/></attr>
</attrs>)",
        "attrs.xml", "未知元素");
}

void testDuplicateKeysRejected() {
    expectSemanticError(
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="1" name="hp" type="int64"/>
<attr id="1" name="max_hp" type="int64"/>
</attrs>)",
        "重复 attr id");

    expectSemanticError(
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="1" name="hp" type="int64"/>
<attr id="2" name="hp" type="int64"/>
</attrs>)",
        "重复 attr name");
}

void testIllegalEnumsRejected() {
    parseExpectingError(
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="1" name="hp" type="int64" sync="PROPX"/>
</attrs>)",
        "attrs.xml", "sync 非法 token");

    parseExpectingError(
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="1" name="hp" type="int64" channel="attr"/>
</attrs>)",
        "attrs.xml", "channel 非法值");

    parseExpectingError(
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="1" name="hp" type="int64" predict="client_guessed"/>
</attrs>)",
        "attrs.xml", "predict 非法 token");

    parseExpectingError(
        R"(<?xml version="1.0"?><messages version="1">
<msg id="10" name="move" dir="C2C" channel="movement"/>
</messages>)",
        "messages.xml", "dir 非法值");
}

void testSyncDbRejected() {
    // Decision #5 landing point: SYNC_DB is storage semantics; the contract rejects it explicitly and points at storage.xml
    parseExpectingError(
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="1" name="hp" type="int64" sync="PROP DB"/>
</attrs>)",
        "attrs.xml", "存储语义禁止进契约");
}

void testWrongRootRejected() {
    ParseResult r = parseAttrsXml(
        R"(<?xml version="1.0"?><messages version="1"/>)", "attrs.xml");
    CHECK(r.errorCount() > 0, "错根元素应报错");
    CHECK(issuesContaining(r, "根元素不匹配") > 0, "应报告根元素不匹配");
}

void testAggregatedErrors() {
    // One bad file should report everything at once, never stopping at the first error (xml-generation §4 deliverable 3)
    ParseResult r = parseAttrsFull(
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="1" name="hp" type="int64" sync="NOPE"/>
<attr id="1" name="hp" type="vec7"/>
<attr id="2" name="hp" type="int64"/>
</attrs>)");
    CHECK(r.errorCount() >= 3, "聚合报错应 >= 3 条，实际 " + std::to_string(r.errorCount()));
}

// ------------------------------------------------------------------ semantic layer

void testIdSegmentRule() {
    expectSemanticError(
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="900" name="orphan" type="int64"/>
</attrs>)",
        "不在任何分段");
}

void testDefaultValueTypeCheck() {
    expectSemanticError(
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="1" name="hp" type="int64" default="abc"/>
</attrs>)",
        "与类型");
    expectSemanticError(
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="1" name="online" type="bool" default="yes"/>
</attrs>)",
        "与类型");
    // Valid default values must not produce errors
    ParseResult ok = parseAttrsFull(
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="1" name="hp" type="int64" default="-5"/>
<attr id="2" name="online" type="bool" default="false"/>
</attrs>)");
    CHECK(ok.ok(), "合法默认值误报:\n" + ok.report());
}

void testAliasRules() {
    // alias-on-alias is rejected
    expectSemanticError(
        R"(<?xml version="1.0"?><attrs version="1">
<alias name="percent" type="int64"/>
<alias name="ratio" type="percent"/>
</attrs>)",
        "别名套别名");
    // unknown underlying is rejected
    expectSemanticError(
        R"(<?xml version="1.0"?><attrs version="1">
<alias name="percent" type="vec7"/>
</attrs>)",
        "别名套别名");
    // shadowing a primitive name is rejected
    expectSemanticError(
        R"(<?xml version="1.0"?><attrs version="1">
<alias name="int64" type="int32"/>
</attrs>)",
        "不得遮蔽基元");
    // A valid alias can be used in attr.type
    ParseResult ok = parseAttrsFull(
        R"(<?xml version="1.0"?><attrs version="1">
<alias name="percent" type="int64"/>
<attr id="10" name="speed" type="percent"/>
</attrs>)");
    CHECK(ok.ok(), "合法别名误报:\n" + ok.report());
    CHECK(ok.contract.attrs[0].type == WireType::Int64, "别名应解析为底层基元类型");
}

void testPredictCombinations() {
    expectSemanticError(
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="1" name="hp" type="int64" predict="none client_predicted"/>
</attrs>)",
        "不允许 none 与其它权限位并存");
    expectSemanticError(
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="1" name="hp" type="int64" predict="client_predicted"/>
</attrs>)",
        "必须可同步");
}

void testErrorCodeRanges() {
    ParseResult r = parseErrorsFull(R"(<?xml version="1.0"?><errors version="1">
<error code="500" name="weird"/>
</errors>)");
    CHECK(r.errorCount() > 0, "错误码分区应报错");
    CHECK(issuesContaining(r, "超出分区") > 0, "应提示错误码分区（docs/19 §4.3）");
}

// ------------------------------------------------------------ slice container declaration surface (named in attribute-sync §2.2 batch 10)----

void testSliceDeclaration() {
    ParseResult ok = parseAttrsFull(
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="7" name="bag_slots" type="int32" slice_count="16" slice_type="int64"/>
</attrs>)");
    CHECK(ok.ok(), "合法 slice 声明误报:\n" + ok.report());
    CHECK(ok.contract.attrs.size() == 1, "应解析出 1 条属性");
    CHECK(ok.contract.attrs[0].sliceCount == 16, "slice_count 应解析为 16");
    CHECK(ok.contract.attrs[0].sliceType == "int64", "slice_type 应解析为元素类型名");
    CHECK(ok.contract.attrs[0].type == WireType::Int32, "容器 type = 长度格语义，独立于元素类型");

    // Round-trip fidelity: the canonical XML output must re-emit both fields (the fixed-point assertion depends on it)
    std::string canonical = writeAttrsXml(ok.contract);
    ParseResult rt = parseAttrsFull(canonical);
    CHECK(rt.ok(), "slice 声明规范输出必须可回读:\n" + rt.report());
    CHECK(rt.contract.attrs == ok.contract.attrs, "slice 声明往返后属性表应相等");
    CHECK(writeAttrsXml(rt.contract) == canonical, "slice 声明规范序列化应为不动点");

    // Paired declaration: giving only one half is an error
    expectSemanticError(
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="7" name="bag_slots" type="int32" slice_count="16"/>
</attrs>)",
        "slice_count 与 slice_type 必须成对声明");
    expectSemanticError(
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="7" name="bag_slots" type="int32" slice_type="int64"/>
</attrs>)",
        "slice_count 与 slice_type 必须成对声明");

    // Lower bound and type resolvability
    expectSemanticError(
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="7" name="bag_slots" type="int32" slice_count="0" slice_type="int64"/>
</attrs>)",
        "slice_count 必须 >= 1");
    expectSemanticError(
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="7" name="bag_slots" type="int32" slice_count="4" slice_type="nonsense"/>
</attrs>)",
        "slice_type 必须是基元或已声明别名");
}

// ------------------------------------------------------------ domains and binding

void testMsgDomainRules() {
    // domain is required (§11.3: client/internal partitioning is a hard rule, never silently defaulted)
    ParseResult r = parseMessagesXml(
        R"(<?xml version="1.0"?><messages version="1">
<msg id="10" name="move" dir="C2S" channel="movement"/>
</messages>)",
        "messages.xml");
    CHECK(issuesContaining(r, "缺少必填属性 'domain'") > 0, "缺 domain 应报必填错误");

    // invalid domain values are rejected
    r = parseMessagesXml(
        R"(<?xml version="1.0"?><messages version="1">
<msg id="10" name="move" dir="C2S" channel="movement" domain="both"/>
</messages>)",
        "messages.xml");
    CHECK(issuesContaining(r, "domain 非法值") > 0, "非法 domain 应报错");

    // invalid binding values are rejected
    r = parseMessagesXml(
        R"(<?xml version="1.0"?><messages version="1">
<msg id="10" name="move" dir="C2S" channel="movement" domain="client" binding="hybrid"/>
</messages>)",
        "messages.xml");
    CHECK(issuesContaining(r, "binding 非法值") > 0, "非法 binding 应报错");

    // Domain partition ranges (§11.3 ①: client 1-899 / internal 900+)
    r = parseMessagesFull(
        R"(<?xml version="1.0"?><messages version="1">
<msg id="900" name="leak" dir="C2S" channel="control" domain="client"/>
</messages>)");
    CHECK(issuesContaining(r, "超出 client 域分段") > 0, "client 域 id 900+ 应报分段错误");

    r = parseMessagesFull(
        R"(<?xml version="1.0"?><messages version="1">
<msg id="100" name="inner" dir="P2P" channel="control" domain="internal"/>
</messages>)");
    CHECK(issuesContaining(r, "超出 internal 域分段") > 0, "internal 域 id <900 应报分段错误");

    // Valid domain assignments produce no errors (free add/delete within a range)
    r = parseMessagesFull(
        R"(<?xml version="1.0"?><messages version="1">
<msg id="899" name="edge_client" dir="S2C" channel="control" domain="client"/>
<msg id="900" name="edge_internal" dir="P2P" channel="control" domain="internal"/>
</messages>)");
    CHECK(r.ok(), "分段边界值合法:\n" + r.report());
}

void testBindingDefaultByChannel() {
    // Defaults by channel (§10.6 v3): events=reflect, movement/attributes/control=native
    ParseResult r = parseMessagesFull(
        R"(<?xml version="1.0"?><messages version="1">
<msg id="10" name="move" dir="C2S" channel="movement" domain="client"/>
<msg id="100" name="chat" dir="C2S" channel="events" domain="client"/>
<msg id="900" name="zone_sync" dir="P2P" channel="events" domain="internal"/>
</messages>)");
    CHECK(r.ok(), "合法消息误报:\n" + r.report());
    CHECK(r.contract.msgs[0].binding == MsgBinding::Native, "movement 缺省 native");
    CHECK(r.contract.msgs[1].binding == MsgBinding::Reflect, "events 缺省 reflect");
    CHECK(r.contract.msgs[2].binding == MsgBinding::Reflect, "internal events 同样缺省 reflect");

    // An explicit declaration overrides the default (framework-family exceptions use explicit binding, vetted in review)
    r = parseMessagesFull(
        R"(<?xml version="1.0"?><messages version="1">
<msg id="100" name="big_event" dir="C2S" channel="events" domain="client" binding="native"/>
</messages>)");
    CHECK(r.ok(), "显式 binding 覆盖应合法:\n" + r.report());
    CHECK(r.contract.msgs[0].binding == MsgBinding::Native, "显式 native 覆盖 events 缺省");
}

void testCrossDomainReferenceRejected() {
    // §11.3 ④: a client-domain message referencing an internal-domain message
    // name -> dedicated ban diagnostic (not a generic unknown-type error)
    ParseResult r = parseMessagesFull(
        R"(<?xml version="1.0"?><messages version="1">
<msg id="900" name="session_blob" dir="P2P" channel="events" domain="internal"/>
<msg id="100" name="invoke" dir="C2S" channel="events" domain="client">
  <field name="payload" type="session_blob"/>
</msg>
</messages>)");
    CHECK(issuesContaining(r, "跨域引用禁令") > 0,
          "client→internal 引用应报跨域禁令，实际:\n" + r.report());
}

void testDomainHashes() {
    // §11.3 ②: dual-domain hash -- input is filtered by domain; internal-only
    // changes do not move client_hash (stable handshake / byte-identical client
    // package), and client-domain changes do not move internal_hash.
    // Bundle split: client surface = client-domain messages + attrs + errors;
    // internal surface = internal-domain messages + entities; the manual version
    // does not enter domain bundles (the full identity including version is still
    // anchored by schema_hash).
    std::string shippedAttrs = readFileOrEmpty(std::string(APOLLO_CONTRACT_DIR) + "/attrs.xml");
    ParseResult pa = parseAttrsXml(shippedAttrs, "attrs.xml");
    CHECK(pa.errorCount() == 0, "域 hash 测试的 attrs 基线应零错误");

    auto build = [&](const std::string& msgsXml, const std::string& entitiesXml) {
        ParseResult r = parseMessagesXml(msgsXml, "messages.xml");
        ParseResult re = parseEntitiesXml(entitiesXml, "entities.xml");
        CHECK(re.errorCount() == 0, "entities 基线应零错误");
        r.contract.aliases = pa.contract.aliases;
        r.contract.attrs = pa.contract.attrs;
        r.contract.errors = pa.contract.errors;
        r.contract.entities = re.contract.entities;
        r.contract = validateAndResolve(std::move(r.contract), r.issues);
        CHECK(r.ok(), "域 hash 测试基线应零错误:\n" + r.report());
        return r.contract;
    };

    const std::string msgsBase =
        R"(<?xml version="1.0"?><messages version="2">
<msg id="10" name="move" dir="C2S" channel="movement" domain="client"/>
<msg id="900" name="zone_sync" dir="P2P" channel="events" domain="internal"/>
</messages>)";
    const std::string msgsMoreInternal =
        R"(<?xml version="1.0"?><messages version="2">
<msg id="10" name="move" dir="C2S" channel="movement" domain="client"/>
<msg id="900" name="zone_sync" dir="P2P" channel="events" domain="internal"/>
<msg id="901" name="rebalance" dir="P2P" channel="events" domain="internal"/>
</messages>)";
    const std::string msgsMoreClient =
        R"(<?xml version="1.0"?><messages version="2">
<msg id="10" name="move" dir="C2S" channel="movement" domain="client"/>
<msg id="11" name="emote" dir="C2S" channel="events" domain="client"/>
<msg id="900" name="zone_sync" dir="P2P" channel="events" domain="internal"/>
</messages>)";
    const std::string entitiesEmpty = R"(<?xml version="1.0"?><entities version="2"/>)";
    const std::string entitiesOne =
        R"(<?xml version="1.0"?><entities version="2"><entity id="Region"/></entities>)";

    Contract c1 = build(msgsBase, entitiesEmpty);
    Contract c2 = build(msgsMoreInternal, entitiesEmpty);  // +internal message
    Contract c3 = build(msgsMoreClient, entitiesEmpty);    // +client message
    Contract c4 = c1;                                      // attr semantic change
    c4.attrs[0].defaultValue = "2000";
    Contract c5 = build(msgsBase, entitiesOne);            // +entity
    Contract c6 = c1;                                      // manual version only
    c6.version = 3;

    const std::string ver = "apollo-gen 0.2.0";
    auto ch = [&](const Contract& c) { return computeDomainHash(c, ver, MsgDomain::Client); };
    auto ih = [&](const Contract& c) { return computeDomainHash(c, ver, MsgDomain::Internal); };

    CHECK(ch(c1).size() == 64 && ih(c1).size() == 64, "域 hash 应为 64 位十六进制");
    CHECK(ch(c1) != ih(c1), "client/internal bundle 输入不同，hash 必互异");

    CHECK(ch(c2) == ch(c1), "internal-only 增消息不得改 client_hash（握手稳定）");
    CHECK(ih(c2) != ih(c1), "internal 增消息必改 internal_hash");
    CHECK(ch(c3) != ch(c1), "client 增消息必改 client_hash");
    CHECK(ih(c3) == ih(c1), "client-only 增消息不得改 internal_hash");

    CHECK(ch(c4) != ch(c1), "attr 语义变更必改 client_hash（attrs 进 client bundle）");
    CHECK(ih(c4) == ih(c1), "attr 变更不得改 internal_hash");
    CHECK(ch(c5) == ch(c1), "entity 变更不得改 client_hash（entities 进 internal bundle）");
    CHECK(ih(c5) != ih(c1), "entity 变更必改 internal_hash");

    CHECK(ch(c6) == ch(c1) && ih(c6) == ih(c1),
          "手工 version 变更不得改域 hash（否则 internal-only 发版会推动客户端包）");
    CHECK(computeSchemaHash(c6, ver) != computeSchemaHash(c1, ver),
          "version 变更必改全量 schema_hash（记账仍有效）");

    CHECK(ch(c1) != computeDomainHash(c1, "apollo-gen 0.3.0", MsgDomain::Client),
          "生成器版本参与域 hash");
}

void testIncludeAggregation() {
    // §11.4 include aggregation: the read layer expands everything into a single
    // document tree -- XSD validation and schema_hash always run on the aggregated
    // whole (physical file splitting does not affect hash stability). Key property:
    // a split-file directory and a single-file directory produce exactly equal
    // models and schema_hash values.
    namespace fs = std::filesystem;
    fs::path tmp = fs::temp_directory_path() / "apollo_contract_include";
    fs::remove_all(tmp);
    fs::create_directories(tmp);
    auto write = [&](const std::string& name, const std::string& content) {
        std::ofstream(tmp / name) << content;
    };
    auto writeBase = [&](const std::string& messagesXml) {
        write("version", "2\n");
        write("attrs.xml",
              "<?xml version=\"1.0\"?><attrs version=\"2\">\n"
              "<attr id=\"1\" name=\"hp\" type=\"int64\" sync=\"PROP\" default=\"1000\"/>\n"
              "</attrs>\n");
        write("messages.xml", messagesXml);
        write("entities.xml", "<?xml version=\"1.0\"?><entities version=\"2\"/>");
        write("errors.xml", "<?xml version=\"1.0\"?><errors version=\"2\"/>");
    };
    const std::string msgMove =
        "<msg id=\"10\" name=\"move\" dir=\"C2S\" channel=\"movement\" domain=\"client\"/>";
    const std::string msgZone =
        "<msg id=\"900\" name=\"zone_sync\" dir=\"P2P\" channel=\"events\" "
        "domain=\"internal\"/>";
    const std::string hdr = "<?xml version=\"1.0\"?>";

    // ---- Equivalence: single file vs split files (hash must be equal)----
    writeBase(hdr + "<messages version=\"2\">\n" + msgMove + "\n" + msgZone + "\n</messages>\n");
    ParseResult mono = parseContractDirectory(tmp.string());
    CHECK(mono.ok(), "单文件基线应零错误:\n" + mono.report());

    writeBase(hdr + "<messages version=\"2\">\n" + msgMove +
              "\n<include href=\"messages_internal.xml\"/>\n</messages>\n");
    write("messages_internal.xml", hdr + "<messages version=\"2\">\n" + msgZone + "\n</messages>\n");
    ParseResult split = parseContractDirectory(tmp.string());
    CHECK(split.ok(), "分文件应零错误:\n" + split.report());
    CHECK(split.contract.msgs == mono.contract.msgs, "聚合后消息表应与单文件相等");
    CHECK(computeSchemaHash(split.contract, "apollo-gen 0.2.0") ==
              computeSchemaHash(mono.contract, "apollo-gen 0.2.0"),
          "物理分文件不得改变 schema_hash（§11.4：hash 对聚合后整体）");

    // A pure-include root (the natural shape for domain-based organization) must also be equivalent
    writeBase(hdr + "<messages version=\"2\">\n"
              "<include href=\"messages_client.xml\"/>\n"
              "<include href=\"messages_internal.xml\"/>\n</messages>\n");
    write("messages_client.xml", hdr + "<messages version=\"2\">\n" + msgMove + "\n</messages>\n");
    ParseResult byDomain = parseContractDirectory(tmp.string());
    CHECK(byDomain.ok(), "纯 include 根应零错误:\n" + byDomain.report());
    CHECK(byDomain.contract.msgs == mono.contract.msgs, "双分片聚合应与单文件相等");

    // ---- Error family ----
    auto expectDirError = [&](const std::string& needle) {
        ParseResult r = parseContractDirectory(tmp.string());
        CHECK(issuesContaining(r, needle) > 0,
              "目录解析应报 \"" + needle + "\"，实际:\n" + r.report());
    };
    // cycle
    writeBase(hdr + "<messages version=\"2\">\n<include href=\"a.xml\"/>\n</messages>\n");
    write("a.xml", hdr + "<messages version=\"2\">\n<include href=\"b.xml\"/>\n</messages>\n");
    write("b.xml", hdr + "<messages version=\"2\">\n<include href=\"a.xml\"/>\n</messages>\n");
    expectDirError("include 环");
    // missing file
    writeBase(hdr + "<messages version=\"2\">\n<include href=\"ghost.xml\"/>\n</messages>\n");
    expectDirError("无法读取/解析 include 文件");
    // root element mismatch
    writeBase(hdr + "<messages version=\"2\">\n<include href=\"wrong_root.xml\"/>\n</messages>\n");
    write("wrong_root.xml",
          hdr + "<attrs version=\"2\">\n<attr id=\"1\" name=\"hp\" type=\"int64\"/>\n</attrs>\n");
    expectDirError("include 根元素不匹配");
    // version mismatch
    writeBase(hdr + "<messages version=\"2\">\n<include href=\"v3.xml\"/>\n</messages>\n");
    write("v3.xml", hdr + "<messages version=\"3\">\n" + msgZone + "\n</messages>\n");
    expectDirError("include version 不一致");
    // Deep include is not expanded (blocked by the strictWalk whitelist)
    writeBase(hdr + "<messages version=\"2\">\n" + msgMove +
              "\n<include href=\"messages_internal.xml\"/>\n</messages>\n");
    write("messages_internal.xml",
          hdr + "<messages version=\"2\">\n" + msgZone +
          "\n<msg id=\"11\" name=\"emote\" dir=\"C2S\" channel=\"events\" domain=\"client\">\n"
          "<include href=\"messages_client.xml\"/>\n</msg>\n</messages>\n");
    write("messages_client.xml", hdr + "<messages version=\"2\"/>\n");
    expectDirError("未知元素");
    // Repeated include: two copies are concatenated -> the duplicate key is caught by the existing rules
    writeBase(hdr + "<messages version=\"2\">\n<include href=\"dup.xml\"/>\n"
              "<include href=\"dup.xml\"/>\n</messages>\n");
    write("dup.xml", hdr + "<messages version=\"2\">\n" + msgZone + "\n</messages>\n");
    expectDirError("重复 msg id");
    // missing href
    writeBase(hdr + "<messages version=\"2\">\n<include/>\n</messages>\n");
    expectDirError("include 缺少必填属性 'href'");
    // include carrying an unknown attribute
    writeBase(hdr + "<messages version=\"2\">\n<include href=\"dup.xml\" src=\"x\"/>\n</messages>\n");
    expectDirError("include 未知属性");

    fs::remove_all(tmp);
}

// ------------------------------------------------------------------ inheritance matrix

void testInheritanceMatrix() {
    ParseResult r = parseEntitiesFull(
        R"(<?xml version="1.0"?><entities version="1">
<entity id="Monster"/>
<entity id="NPC" parent="Monster"/>
<entity id="Avatar" parent="Monster"/>
<entity id="Player" parent="Avatar"/>
</entities>)");
    CHECK(r.ok(), "合法继承误报:\n" + r.report());
    const auto& es = r.contract.entities;
    auto find = [&](const std::string& n) -> const EntityDef* {
        for (const auto& e : es)
            if (e.name == n) return &e;
        return nullptr;
    };
    CHECK(find("Monster")->ancestors.empty(), "根实体无祖先");
    CHECK(find("NPC")->ancestors.size() == 1 && find("NPC")->ancestors[0] == "Monster",
          "NPC 祖先链 = [Monster]");
    CHECK(find("Player")->ancestors.size() == 2 &&
              find("Player")->ancestors[0] == "Monster" &&
              find("Player")->ancestors[1] == "Avatar",
          "Player 祖先链 = [Monster, Avatar]（根在前）");
}

void testInheritanceCycleRejected() {
    ParseResult r = parseEntitiesFull(
        R"(<?xml version="1.0"?><entities version="1">
<entity id="A" parent="B"/>
<entity id="B" parent="A"/>
</entities>)");
    CHECK(r.errorCount() > 0, "继承环必须报错（§16.7.2：两家 .def 都没做）");
    CHECK(issuesContaining(r, "继承环") > 0, "应点名继承环");
}

void testInheritanceDanglingParentRejected() {
    ParseResult r = parseEntitiesFull(
        R"(<?xml version="1.0"?><entities version="1">
<entity id="A" parent="Ghost"/>
</entities>)");
    CHECK(r.errorCount() > 0, "悬垂 parent 必须报错");
    CHECK(issuesContaining(r, "不存在") > 0, "应提示 parent 不存在");
}

// ------------------------------------------------------------ G-6 attribute expansion

/// Combined entity + attribute parsing (a single-file test form of the directory-level
/// contract: attribute reference adjudication needs the attrs table)
ParseResult parseEntitiesWithAttrs(const std::string& entitiesXml,
                                   const std::string& attrsXml) {
    ParseResult ra = parseAttrsXml(attrsXml, "attrs.xml");
    ParseResult r = parseEntitiesXml(entitiesXml, "entities.xml");
    r.contract.aliases = std::move(ra.contract.aliases);
    r.contract.attrs = std::move(ra.contract.attrs);
    r.contract = validateAndResolve(std::move(r.contract), r.issues);
    return r;
}

void testEntityAttrExpansion() {
    ParseResult r = parseEntitiesWithAttrs(
        R"(<?xml version="1.0"?><entities version="1">
<entity id="Monster"><attr name="level"/><attr name="hp"/></entity>
<entity id="NPC" parent="Monster"><attr name="gold"/></entity>
<entity id="Avatar"><attr name="hp"/></entity>
</entities>)",
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="1" name="hp" type="int64" sync="PROP"/>
<attr id="20" name="gold" type="int64" sync="SELF"/>
<attr id="300" name="level" type="int32" sync="PROP"/>
</attrs>)");
    CHECK(r.ok(), "合法属性绑定误报:\n" + r.report());
    const auto& es = r.contract.entities;
    auto find = [&](const std::string& n) -> const EntityDef* {
        for (const auto& e : es)
            if (e.name == n) return &e;
        return nullptr;
    };
    // Own declarations preserve declaration order; the expanded set is ascending
    // by id (out-of-order declaration input does not leak into the expansion order)
    const EntityDef* m = find("Monster");
    CHECK(m->ownAttrs.size() == 2 && m->ownAttrs[0] == "level" && m->ownAttrs[1] == "hp",
          "Monster 本体声明保留声明序");
    CHECK(m->flattenedAttrs.size() == 2 && m->flattenedAttrs[0] == 1 &&
              m->flattenedAttrs[1] == 300,
          "根实体展开集 = 本体集（按 id 升序）");
    const EntityDef* npc = find("NPC");
    CHECK(npc->ownAttrs.size() == 1 && npc->ownAttrs[0] == "gold", "NPC 本体声明");
    CHECK(npc->flattenedAttrs.size() == 3 && npc->flattenedAttrs[0] == 1 &&
              npc->flattenedAttrs[1] == 20 && npc->flattenedAttrs[2] == 300,
          "NPC 展开集 = Monster 集 ∪ 本体（生成期拍平）");
    CHECK(find("Avatar")->flattenedAttrs.size() == 1 &&
              find("Avatar")->flattenedAttrs[0] == 1,
          "无继承实体展开集 = 本体集");
}

void testEntityAttrDanglingRejected() {
    const std::string attrs = R"(<?xml version="1.0"?><attrs version="1">
<attr id="1" name="hp" type="int64" sync="PROP"/>
</attrs>)";
    ParseResult r = parseEntitiesWithAttrs(
        R"(<?xml version="1.0"?><entities version="1">
<entity id="A"><attr name="mana"/></entity>
</entities>)", attrs);
    CHECK(r.errorCount() > 0, "悬垂属性引用必须报错");
    CHECK(issuesContaining(r, "不存在") > 0, "应提示属性名不存在");
    // On the single-file path, with no attribute table, dangling is likewise
    // reported (entities with declarations must be parsed with a merged attribute table)
    ParseResult solo = parseEntitiesFull(
        R"(<?xml version="1.0"?><entities version="1">
<entity id="A"><attr name="hp"/></entity>
</entities>)");
    CHECK(issuesContaining(solo, "不存在") > 0, "无属性表时属性引用应报悬垂");
}

void testEntityAttrRedeclareRejected() {
    ParseResult r = parseEntitiesWithAttrs(
        R"(<?xml version="1.0"?><entities version="1">
<entity id="Monster"><attr name="hp"/></entity>
<entity id="NPC" parent="Monster"><attr name="hp"/></entity>
</entities>)",
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="1" name="hp" type="int64" sync="PROP"/>
</attrs>)");
    CHECK(r.errorCount() > 0, "子重复声明祖先属性必须报错");
    CHECK(issuesContaining(r, "重复") > 0, "应点名重复声明");
}

void testEntityAttrDupOwnRejected() {
    ParseResult r = parseEntitiesWithAttrs(
        R"(<?xml version="1.0"?><entities version="1">
<entity id="A"><attr name="hp"/><attr name="hp"/></entity>
</entities>)",
        R"(<?xml version="1.0"?><attrs version="1">
<attr id="1" name="hp" type="int64" sync="PROP"/>
</attrs>)");
    CHECK(r.errorCount() > 0, "本体内重复声明必须报错");
    CHECK(issuesContaining(r, "重复声明") > 0, "应点名本体内重复");
}

void testEntitiesRoundTripAndFixpoint() {
    std::string shippedAttrs = readFileOrEmpty(std::string(APOLLO_CONTRACT_DIR) + "/attrs.xml");
    std::string shipped =
        readFileOrEmpty(std::string(APOLLO_CONTRACT_DIR) + "/entities.xml");
    CHECK(!shipped.empty(), "随仓 entities.xml 应可读");
    ParseResult p1 = parseEntitiesWithAttrs(shipped, shippedAttrs);
    CHECK(p1.ok(), "随仓 entities.xml 必须零错误:\n" + p1.report());

    std::string canonical = writeEntitiesXml(p1.contract);
    ParseResult p2 = parseEntitiesWithAttrs(canonical, shippedAttrs);
    CHECK(p2.ok(), "规范输出必须可回读:\n" + p2.report());
    CHECK(p2.contract.entities == p1.contract.entities,
          "往返后实体表应相等（含 ownAttrs/flattenedAttrs）");
    CHECK(writeEntitiesXml(p2.contract) == canonical, "规范序列化应为不动点");
}

// ------------------------------------------------------------ round-trip and hash

void testRoundTripAndFixpoint() {
    std::string shipped = readFileOrEmpty(std::string(APOLLO_CONTRACT_DIR) + "/attrs.xml");
    CHECK(!shipped.empty(), "随仓 attrs.xml 应可读");
    ParseResult p1 = parseAttrsFull(shipped);
    CHECK(p1.ok(), "随仓 attrs.xml 必须零错误:\n" + p1.report());

    std::string canonical = writeAttrsXml(p1.contract);
    ParseResult p2 = parseAttrsFull(canonical);
    CHECK(p2.ok(), "规范输出必须可回读:\n" + p2.report());
    CHECK(p2.contract.attrs == p1.contract.attrs, "往返后属性表应相等");
    CHECK(p2.contract.aliases == p1.contract.aliases, "往返后别名表应相等");
    CHECK(p2.contract.version == p1.contract.version, "往返后 version 应相等");

    // Fixed point: write(parse(write(c))) == write(c)
    CHECK(writeAttrsXml(p2.contract) == canonical, "规范序列化应为不动点");

    // Re-parse after shuffling the layout (newlines / comments / reordering) ->
    // semantic equivalence (consistent with hash and round-trip)
    std::string shuffled =
        R"(<?xml version="1.0"?><attrs version="1">
<!-- 注释与空白差异不应影响语义 -->
<attr id="20" name="gold" type="int64" sync="SELF"   default="0" />
<attr id="1" name="hp" type="int64" sync="PROP" default="1000"/>
</attrs>)";
    ParseResult p3 = parseAttrsFull(shuffled);
    CHECK(p3.ok(), "乱序样本应可解析:\n" + p3.report());
    std::string c3 = writeAttrsXml(p3.contract);
    ParseResult p4 = parseAttrsFull(c3);
    CHECK(p4.ok() && p4.contract.attrs == p3.contract.attrs, "乱序样本往返应等价");
}

void testMessagesRoundTripAndFixpoint() {
    // Single-file parsing does not carry the attrs.xml alias table -- fetch and
    // inject the shipped aliases before full validation (heartbeat.client_ms uses
    // the alias timestamp; directory-level parsing does not have this problem)
    std::string shippedAttrs = readFileOrEmpty(std::string(APOLLO_CONTRACT_DIR) + "/attrs.xml");
    ParseResult pa = parseAttrsXml(shippedAttrs, "attrs.xml");
    auto parseMsgsWithAliases = [&](const std::string& xml) {
        ParseResult r = parseMessagesXml(xml, "messages.xml");
        r.contract.aliases = pa.contract.aliases;
        r.contract = validateAndResolve(std::move(r.contract), r.issues);
        return r;
    };

    std::string shipped = readFileOrEmpty(std::string(APOLLO_CONTRACT_DIR) + "/messages.xml");
    CHECK(!shipped.empty(), "随仓 messages.xml 应可读");
    ParseResult p1 = parseMsgsWithAliases(shipped);
    CHECK(p1.ok(), "随仓 messages.xml 必须零错误:\n" + p1.report());

    std::string canonical = writeMessagesXml(p1.contract);
    ParseResult p2 = parseMsgsWithAliases(canonical);
    CHECK(p2.ok(), "规范输出必须可回读:\n" + p2.report());
    CHECK(p2.contract.msgs == p1.contract.msgs, "往返后消息表应相等（含 domain/binding）");
    // Fixed point: write(parse(write(c))) == write(c) -- the premise that binding writes the resolved value
    CHECK(writeMessagesXml(p2.contract) == canonical, "规范序列化应为不动点");

    // Explicit binding input and default binding input have the same canonical
    // form (identical after default expansion)
    ParseResult p3 = parseMsgsWithAliases(
        R"(<?xml version="1.0"?><messages version="1">
<msg id="10" name="move" dir="C2S" channel="movement" domain="client" binding="native"/>
</messages>)");
    ParseResult p4 = parseMsgsWithAliases(
        R"(<?xml version="1.0"?><messages version="1">
<msg id="10" name="move" dir="C2S" channel="movement" domain="client"/>
</messages>)");
    CHECK(writeMessagesXml(p3.contract) == writeMessagesXml(p4.contract),
          "缺省 binding 展开后规范形态应与显式声明一致");
}

void testSha256KnownVector() {
    CHECK(Sha256::hex("abc") ==
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "SHA-256(\"abc\") 已知向量");
    CHECK(Sha256::hex("") ==
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "SHA-256(\"\") 已知向量");
    // Crossing a block boundary (>64 bytes)
    std::string long_input(200, 'x');
    CHECK(Sha256::hex(long_input).size() == 64, "长输入仍产出 64 位十六进制");
}

void testSchemaHashStability() {
    std::string shipped = readFileOrEmpty(std::string(APOLLO_CONTRACT_DIR) + "/attrs.xml");
    ParseResult p1 = parseAttrsFull(shipped);
    std::string h1 = computeSchemaHash(p1.contract, "apollo-gen 0.1.0");

    // Layout changes do not affect the hash (canonical content is the input)
    ParseResult p2 = parseAttrsFull(writeAttrsXml(p1.contract));
    std::string h2 = computeSchemaHash(p2.contract, "apollo-gen 0.1.0");
    CHECK(h1 == h2, "排版变化不应改变 schema_hash");
    CHECK(h1.size() == 64, "hash 应为 64 位十六进制");

    // Semantic changes must change the hash (even if the manual version was not bumped)
    Contract mutated = p1.contract;
    mutated.attrs[0].defaultValue = "2000";
    std::string h3 = computeSchemaHash(mutated, "apollo-gen 0.1.0");
    CHECK(h1 != h3, "语义变化必须改变 schema_hash（防漏改版本号）");

    // Generator version participates in the hash
    std::string h4 = computeSchemaHash(p1.contract, "apollo-gen 0.2.0");
    CHECK(h1 != h4, "生成器版本变化应反映在 hash");
}

// ------------------------------------------------------------ in-repo contract directory

void testShippedContractDirectory() {
    ParseResult r = parseContractDirectory(APOLLO_CONTRACT_DIR);
    if (!r.ok()) std::cerr << r.report();
    CHECK(r.ok(), "随仓契约目录必须零错误通过");
    CHECK(r.contract.version == 3, "随仓 version 应为 3（v3 = 实体属性展开批）");
    CHECK(r.contract.attrs.size() >= 20, "随仓属性应 >= 20 条");
    CHECK(r.contract.msgs.size() == 102,
          "随仓消息应为 102 条（client 24：框架 4 + P1-1 换幕 2 + 登录族 2 + "
          "Guild/Party 10 + Squad 6；internal 78：会话目录族 4 + 目录快照 2 + "
          "P1-6 重连/保活 3 + 网关指派 2 + 玩家生命周期 8 + 副本实例族 2 + "
          "战斗族 3 + P3-2 cell 意图族 6 + logger push 1 + metrics push 1 + "
          "internal 信封 1 + 玩家迁移族 6 + client deliver 1 + link RPC 2 + "
          "migrate 编排 2 + debug eval 族 2 + cell 意图族 7（946-951 + 977 "
          "leave）+ module rollout 2 + "
          "gateway drain 2 + world drain 2 + score credit 2 + cell 注册族 3 + "
          "服务目录注册族 2 + cell 缩容命令族 2 + 对账自报 1 + 位置投影 1 + "
          "销毁回执 1 + 动态创建分配族 2 + 准入凭证族 5）");
    CHECK(r.contract.errors.size() >= 6, "随仓错误码应 >= 6 条");
    // Domain partition sanity check (§11.3): all client 1-899 are client-domain,
    // all internal 900+ are internal-domain; binding defaults by channel
    // (§10.6: control/movement/attributes=native, events=reflect) -- the client
    // surface is the framework fixed message family (native), and P1-2 directory
    // event families ride the events channel (reflect, the in-process event
    // surface; the bus comes only in P3)
    for (const auto& m : r.contract.msgs) {
        const bool internal = m.id >= 900;
        CHECK((m.domain == MsgDomain::Internal) == internal,
              "消息分域与 id 分段必须一致（1-899 client / 900+ internal）: " + m.name);
        if (internal) {
            CHECK(m.binding == MsgBinding::Reflect && m.channel == "events",
                  "internal 事件族走 events 通道（reflect 缺省）: " + m.name);
        } else {
            CHECK(m.binding == MsgBinding::Native,
                  "client 面全为框架固定消息族（native）: " + m.name);
        }
    }
    for (const auto& a : r.contract.attrs) {
        CHECK((a.syncMask & kSyncDbBanned) == 0,
              "任何属性都不得携带 SYNC_DB 位（决策 #5）: " + a.name);
    }
    // Machine-checkable form of decision #5: the model has no persistence members --
    // cross-check once more here by name
    for (const auto& a : r.contract.attrs) {
        CHECK(a.name.find("persist") == std::string::npos &&
                  a.name.find("storage") == std::string::npos,
              "属性名不得携带存储词汇: " + a.name);
    }
    // G-6 expansion surface: expanded set is ascending with no duplicates; an NPC's
    // pure-inheritance expanded set == the Monster set
    const EntityDef* monsterDef = nullptr;
    const EntityDef* npcDef = nullptr;
    for (const auto& e : r.contract.entities) {
        CHECK(std::is_sorted(e.flattenedAttrs.begin(), e.flattenedAttrs.end()),
              "展开集必须按 id 升序: " + e.name);
        CHECK(std::adjacent_find(e.flattenedAttrs.begin(), e.flattenedAttrs.end()) ==
                  e.flattenedAttrs.end(),
              "展开集不得有重复: " + e.name);
        if (e.name == "Monster") monsterDef = &e;
        if (e.name == "NPC") npcDef = &e;
    }
    CHECK(monsterDef != nullptr && npcDef != nullptr &&
              npcDef->flattenedAttrs == monsterDef->flattenedAttrs &&
              !npcDef->flattenedAttrs.empty(),
          "NPC 纯继承：展开集恰为 Monster 集");
}

void testContractDirectoryErrors() {
    namespace fs = std::filesystem;
    fs::path tmp = fs::temp_directory_path() / "apollo_contract_test_dir";
    fs::create_directories(tmp);
    // missing-file scenario
    {
        ParseResult r = parseContractDirectory(tmp.string());
        CHECK(r.errorCount() > 0, "缺文件必须报错");
        CHECK(issuesContaining(r, "无法读取") >= 1, "应点名无法读取");
    }
    // version-mismatch scenario
    {
        std::ofstream(tmp / "version") << "2\n";
        std::ofstream(tmp / "attrs.xml")
            << "<?xml version=\"1.0\"?><attrs version=\"9\"/>";
        ParseResult r = parseContractDirectory(tmp.string());
        CHECK(issuesContaining(r, "不一致") > 0, "文件间 version 不一致应报错");
        ParseResult v = parseAttrsXml(readFileOrEmpty((tmp / "attrs.xml").string()),
                                      "attrs.xml");
        CHECK(v.errorCount() == 0, "单文件 version=9 本身合法");
    }
    // version file with a bad value
    {
        std::ofstream(tmp / "version") << "abc\n";
        std::ofstream(tmp / "attrs.xml") << "<?xml version=\"1.0\"?><attrs version=\"1\"/>";
        ParseResult r = parseContractDirectory(tmp.string());
        CHECK(issuesContaining(r, "0-65535") > 0, "坏 version 应报 0-65535");
    }
    fs::remove_all(tmp);
}

}  // namespace

int main() {
    testMisspelledElementRejected();
    testMisspelledAttributeRejected();
    testPersistElementChildRejected();
    testDuplicateKeysRejected();
    testIllegalEnumsRejected();
    testSyncDbRejected();
    testWrongRootRejected();
    testAggregatedErrors();
    testIdSegmentRule();
    testDefaultValueTypeCheck();
    testAliasRules();
    testPredictCombinations();
    testSliceDeclaration();
    testErrorCodeRanges();
    testMsgDomainRules();
    testBindingDefaultByChannel();
    testCrossDomainReferenceRejected();
    testDomainHashes();
    testIncludeAggregation();
    testInheritanceMatrix();
    testInheritanceCycleRejected();
    testInheritanceDanglingParentRejected();
    testEntityAttrExpansion();
    testEntityAttrDanglingRejected();
    testEntityAttrRedeclareRejected();
    testEntityAttrDupOwnRejected();
    testEntitiesRoundTripAndFixpoint();
    testRoundTripAndFixpoint();
    testMessagesRoundTripAndFixpoint();
    testSha256KnownVector();
    testSchemaHashStability();
    testShippedContractDirectory();
    testContractDirectoryErrors();

    if (g_failures == 0) {
        std::cout << "apollo_contract_tests: ALL PASS\n";
        return 0;
    }
    std::cout << "apollo_contract_tests: " << g_failures << " FAILURE(S)\n";
    return 1;
}
