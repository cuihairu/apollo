#pragma once

#include <map>
#include <string>

namespace apollo {
namespace ipc {

// Shared serialization helpers for the sqlite_service_discovery split TUs (single definition in
// sqlite_service_discovery.cpp -- the former anonymous-namespace helpers are now
// namespace-level declarations; call sites in each split TU keep their unqualified names)
std::string metadataToJson(const std::map<std::string, std::string>& metadata);
std::map<std::string, std::string> jsonToMetadata(const std::string& json);

} // namespace ipc
} // namespace apollo
