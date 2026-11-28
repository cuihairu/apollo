/**
 * @file contract_writer.hpp
 * @brief Canonical contract serialization (canonical XML) -- underpins "parse
 * round-trip" and "diff stability".
 *
 * Canonical form: compact, one attribute per line; empty optional attributes are
 * omitted entirely; sync/predict are xs:list (whitespace separated); elements are
 * ordered ascending by id (or name/code). The round-trip test asserts
 * parse(write(parse(x))) == parse(x), and write is a fixed point:
 * write(parse(write(c))) == write(c).
 */

#pragma once

#include "apollo/contract/contract_model.hpp"

#include <string>

namespace apollo::contract {

/// Serialize to the canonical attrs.xml / messages.xml / entities.xml / errors.xml full text.
/// Uses only model data (independent of the input formatting); the output is constant.
std::string writeAttrsXml(const Contract& c);
std::string writeMessagesXml(const Contract& c);
std::string writeEntitiesXml(const Contract& c);
std::string writeErrorsXml(const Contract& c);

/// The input string for schema_hash: the four canonical file texts plus the version line, concatenated (fixed order).
std::string canonicalBundle(const Contract& c);

/// The input string for the dual-domain hash (sdk-contract §11.3 ②): the input is
/// filtered by domain -- the client bundle = client-domain messages + attrs + errors
/// (the semantic surface of client deliverables, in one-to-one correspondence with
/// semantic.json / the client bin); the internal bundle = internal-domain messages +
/// entities (the server-private surface).
/// The manual version never enters a domain bundle (version moves with any change;
/// if it went into a bundle, an internal-only change would also push client_hash,
/// breaking the "stable handshake / byte-identical client package" invariant); the
/// full identity (including version) is still anchored by canonicalBundle.
std::string canonicalDomainBundle(const Contract& c, MsgDomain domain);

}  // namespace apollo::contract
