/**
 * @file service_endpoint_ex.cpp
 * @brief Extended service endpoint implementation
 */

#include "apollo/ipc/service_endpoint_ex.h"
#include <sstream>
#include <algorithm>

namespace apollo {
namespace ipc {

//==============================================================================
// ServiceEndpointEx serialization
//==============================================================================

std::string ServiceEndpointEx::toJsonEx() const {
    std::ostringstream oss;

    oss << "{"
        << "\"id\":\"" << id << "\","
        << "\"host\":\"" << host << "\","
        << "\"port\":" << port << ","
        << "\"protocol\":\"" << protocol << "\","
        << "\"healthy\":" << (healthy ? "true" : "false") << ","
        << "\"weight\":" << weight << ","
        << "\"lastHeartbeat\":" << lastHeartbeat << ","

        // Extended fields
        << "\"transportMask\":" << static_cast<uint8_t>(transportMask) << ","

        // Address information
        << "\"shmAddress\":{"
        << "\"serverHost\":\"" << shmAddress.serverHost << "\","
        << "\"serverPort\":" << shmAddress.serverPort << ","
        << "\"protocol\":\"" << shmAddress.protocol << "\","
        << "\"unixPath\":\"" << shmAddress.unixPath << "\","
        << "\"shmName\":\"" << shmAddress.shmName << "\""
        << "},"

        << "\"unixAddress\":{"
        << "\"serverHost\":\"" << unixAddress.serverHost << "\","
        << "\"serverPort\":" << unixAddress.serverPort << ","
        << "\"protocol\":\"" << unixAddress.protocol << "\","
        << "\"unixPath\":\"" << unixAddress.unixPath << "\""
        << "},"

        << "\"tcpAddress\":{"
        << "\"serverHost\":\"" << tcpAddress.serverHost << "\","
        << "\"serverPort\":" << tcpAddress.serverPort << ","
        << "\"protocol\":\"" << tcpAddress.protocol << "\""
        << "},"

        // Deployment information
        << "\"pid\":\"" << pid << "\","
        << "\"startTime\":" << startTime << ","
        << "\"dataCenter\":\"" << dataCenter << "\","
        << "\"rack\":\"" << rack << "\","
        << "\"hostId\":" << static_cast<int>(hostId) << ","
        << "\"priority\":" << static_cast<int>(priority) << ","

        // Metadata
        << "\"metadata\":{";

    bool first = true;
    for (const auto& [k, v] : metadata) {
        if (!first) oss << ",";
        oss << "\"" << k << "\":\"" << v << "\"";
        first = false;
    }

    oss << "}}";
    return oss.str();
}

ServiceEndpointEx ServiceEndpointEx::fromJsonEx(const std::string& json) {
    ServiceEndpointEx ex;

    // Simplified parser; production should use nlohmann/json
    // TODO: full JSON parsing

    // Parse from the base ServiceEndpoint
    size_t pos;

    if ((pos = json.find("\"id\":")) != std::string::npos) {
        size_t start = json.find("\"", pos + 5) + 1;
        size_t end = json.find("\"", start);
        ex.id = json.substr(start, end - start);
    }

    if ((pos = json.find("\"host\":")) != std::string::npos) {
        size_t start = json.find("\"", pos + 7) + 1;
        size_t end = json.find("\"", start);
        ex.host = json.substr(start, end - start);
    }

    if ((pos = json.find("\"port\":")) != std::string::npos) {
        size_t start = pos + 7;
        size_t end = json.find(",", start);
        if (end == std::string::npos) end = json.find("}", start);
        ex.port = static_cast<uint16_t>(std::stoi(json.substr(start, end - start)));
    }

    return ex;
}

//==============================================================================
// LocalFirstSelector implementation
//==============================================================================

ServiceEndpointEx LocalFirstSelector::select(
    const std::vector<ServiceEndpointEx>& endpoints) const {

    if (endpoints.empty()) return {};

    // First filter locally reachable endpoints
    auto localEndpoints = filterLocal(endpoints);

    // If there are local endpoints, prefer them
    if (!localEndpoints.empty()) {
        // Sort by priority and take the first
        auto sorted = sortByPriority(std::move(localEndpoints));

        // Pick randomly among endpoints of the same priority
        if (sorted.size() > 1) {
            static thread_local std::random_device rd;
            static thread_local std::mt19937 gen(rd());
            std::uniform_int_distribution<size_t> dist(0,
                std::min(sorted.size(), size_t(3)) - 1);  // Pick randomly among the first three
            return sorted[dist(gen)];
        }
        return sorted[0];
    }

    // No local endpoint: return the first remote endpoint (already sorted by priority)
    auto sorted = sortByPriority(endpoints);
    return sorted[0];
}

std::vector<ServiceEndpointEx> LocalFirstSelector::filterLocal(
    const std::vector<ServiceEndpointEx>& endpoints) const {

    std::vector<ServiceEndpointEx> result;

    for (const auto& ep : endpoints) {
        // Check whether the data center and host match
        bool sameDataCenter = (config_.localDataCenter == "0" ||
                               config_.localDataCenter == ep.dataCenter);

        bool sameHost = (config_.localHost == "0" ||
                         config_.localHost == ep.host ||
                         config_.localHost == ep.tcpAddress.serverHost);

        if (sameDataCenter && sameHost) {
            result.push_back(ep);
        }
    }

    return result;
}

std::vector<ServiceEndpointEx> LocalFirstSelector::sortByPriority(
    std::vector<ServiceEndpointEx> endpoints) const {

    std::sort(endpoints.begin(), endpoints.end(),
        [](const ServiceEndpointEx& a, const ServiceEndpointEx& b) {
            // Sort by priority; a lower number means higher priority
            return static_cast<int>(a.priority) < static_cast<int>(b.priority);
        });

    return endpoints;
}

} // namespace ipc
} // namespace apollo
