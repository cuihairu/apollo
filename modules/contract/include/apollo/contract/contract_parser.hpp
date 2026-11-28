/**
 * @file contract_parser.hpp
 * @brief Strict contract parser (the main body of layer ② of the four-layer
 * funnel in xml-generation §5).
 *
 * Responsibilities:
 *  - Structural strictness: pugixml traversal + whitelist (any element/attribute
 *    name outside the whitelist is an error) -- "misspelled tags must be errors,
 *    never silently defaulted" (decision #3, a hardening over KBEngine's
 *    parse-without-validation). The XSD (apollo.xsd, xmllint CI gate) and this
 *    layer are a double safeguard.
 *  - Semantic rules (not expressible in XSD): alias resolution/cycles, default
 *    value type checks, ID partition ranges, SYNC_DB ban, entity parent dangling
 *    / cycle detection / generation-time expansion, storage vocabulary rejection.
 *  - Aggregated diagnostics: collect every issue and return them at once
 *    (xml-generation §4 deliverable 3); never stop at the first error.
 *
 * This library is linked only by sdks/gen and the tests -- runtime services
 * consume the generated artifacts and must never link the parser (decision #4).
 */

#pragma once

#include "apollo/contract/contract_model.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace apollo::contract {

/// A single diagnostic (file:line + xpath-style path + message)
struct Issue {
    std::string file;
    int line = 0;
    std::string path;      ///< e.g. /attrs/attr[@name='hp']
    std::string message;

    std::string toString() const;
};

/// Parse result: model + all diagnostics. Generation is allowed only when errorCount()==0.
struct ParseResult {
    Contract contract;
    std::vector<Issue> issues;

    size_t errorCount() const;
    bool ok() const { return errorCount() == 0; }
    /// Human-readable aggregated output (one entry per line, with file:line)
    std::string report() const;
};

/// Parse an entire contract directory (attrs.xml / messages.xml / entities.xml / errors.xml / version).
/// Any missing file or invalid version is recorded in issues.
ParseResult parseContractDirectory(const std::string& dir);

/// include aggregation (sdk-contract §11.4): read the root file and recursively
/// expand <include href="..."/> among its direct children into a single document
/// tree (expanded manually with pugixml, not XInclude -- zero new dependencies).
/// XSD validation and schema_hash always run on the aggregated whole -- physical
/// file splitting does not affect hash stability.
/// Rules: include is recognized only among direct children of the root (deeper
/// includes are blocked by the strictWalk whitelist); the included file's root
/// element name must match the including document's and its version must agree;
/// cycles / missing files / root mismatch / version mismatch all go into issues;
/// href is resolved relative to the referring file's own directory; repeated
/// includes may be concatenated (duplicate keys are caught by the existing
/// dedup rules). Issues are recorded in issues; returns the aggregated XML text
/// (with no include nodes; when there are no includes the original text is
/// returned so line-number diagnostics are unaffected by reformatting).
/// The single-file parseXxxXml functions do not expand -- include is a directory
/// read-layer capability (no filesystem context available there).
std::string expandIncludes(const std::string& xml, const std::string& filePath,
                           std::vector<Issue>& issues);

/// Single-file parsing (for tests; from in-memory XML). Each function fills only its corresponding part of Contract.
ParseResult parseAttrsXml(std::string_view xml, const std::string& fileName);
ParseResult parseMessagesXml(std::string_view xml, const std::string& fileName);
ParseResult parseEntitiesXml(std::string_view xml, const std::string& fileName);
ParseResult parseErrorsXml(std::string_view xml, const std::string& fileName);

/// Cross-file semantic validation + entity expansion (the final step inside
/// parseContractDirectory; single-file parsers do not run cross-file rules, so
/// tests may call this directly). Appends to issues, returns the expanded model copy.
Contract validateAndResolve(Contract contract, std::vector<Issue>& issues);

/// Read version file content (a single numeric line). Returns 0 and writes an issue on failure.
uint16_t parseVersionFile(std::string_view text, std::vector<Issue>& issues,
                          const std::string& fileName);

}  // namespace apollo::contract
