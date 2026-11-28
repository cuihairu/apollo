/**
 * @file rest_client.cpp
 * @brief libcurl-based REST client implementation (similar to Spring RestTemplate)
 */

#include "apollo/net/http/rest_client.h"
#include <cstdint>
#include <sstream>
#include <iomanip>
#include <cstring>
#include <mutex>

// libcurl is a mandatory dependency of this target (net-abstraction §5.10 ruling ①: curl goes
// into vcpkg, the APOLLO_CURL_STUB stub path is deleted — keeping a stub alongside the real
// implementation is a negative asset)
#include <curl/curl.h>

namespace apollo {
namespace net {
namespace http {

//==============================================================================
// libcurl initialization
//==============================================================================

namespace detail {
    struct CurlInitializer {
        CurlInitializer() {
            curl_global_init(CURL_GLOBAL_ALL);
        }
        ~CurlInitializer() {
            curl_global_cleanup();
        }
    };

    static CurlInitializer g_curlInit;

    // URL encoding
    inline std::string urlEncode(const std::string& str) {
        CURL* curl = curl_easy_init();
        if (!curl) return str;

        char* encoded = curl_easy_escape(curl, str.c_str(), static_cast<int>(str.length()));
        std::string result;
        if (encoded) {
            result = encoded;
            curl_free(encoded);
        }
        curl_easy_cleanup(curl);
        return result;
    }

    // ---- outbound destination whitelist (net-abstraction §5.10 SSRF surface) ----
    // Three entry forms: exact hostname / leading-dot suffix (subdomains) / IPv4 CIDR network.
    // The subject of matching is the URL's literal host — a domain entry does not cover an IP
    // resolved via DNS. Entries cannot be appended at runtime (given at RestTemplateBuilder
    // construction time).

    inline char toLowerAscii(char c) {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
    }

    // Extract host from scheme://[userinfo@]host[:port] (drop port, drop userinfo, lowercase)
    inline std::string urlHost(const std::string& url) {
        static const std::string kSchemeSep = "://";
        const std::size_t scheme = url.find(kSchemeSep);
        std::size_t begin = (scheme == std::string::npos) ? 0 : scheme + kSchemeSep.size();
        std::size_t end = url.size();
        for (std::size_t i = begin; i < url.size(); ++i) {
            const char c = url[i];
            if (c == '/' || c == '?' || c == '#') {
                end = i;
                break;
            }
        }
        std::string authority = url.substr(begin, end - begin);
        const std::size_t at = authority.rfind('@');
        if (at != std::string::npos) {
            authority = authority.substr(at + 1);
        }
        if (!authority.empty() && authority.front() == '[') {  // IPv6 literal
            const std::size_t close = authority.find(']');
            if (close != std::string::npos) {
                authority = authority.substr(0, close + 1);
            }
        } else {  // IPv4 / domain: the port follows the first ':'
            const std::size_t colon = authority.find(':');
            if (colon != std::string::npos) {
                authority = authority.substr(0, colon);
            }
        }
        for (char& c : authority) {
            c = toLowerAscii(c);
        }
        return authority;
    }

    inline bool ipv4ToU32(const std::string& host, std::uint32_t& out) {
        std::uint32_t value = 0;
        std::size_t begin = 0;
        for (int octet = 0; octet < 4; ++octet) {
            const std::size_t dot = host.find('.', begin);
            const std::size_t field_end = (dot == std::string::npos) ? host.size() : dot;
            if (begin >= field_end || field_end - begin > 3) {
                return false;
            }
            std::uint32_t n = 0;
            for (std::size_t i = begin; i < field_end; ++i) {
                const char c = host[i];
                if (c < '0' || c > '9') {
                    return false;
                }
                n = n * 10 + static_cast<std::uint32_t>(c - '0');
                if (n > 255) {
                    return false;
                }
            }
            value = (value << 8) | n;
            begin = (dot == std::string::npos) ? field_end : dot + 1;
        }
        out = value;
        return begin == host.size();
    }

    // Match an entry against a host: exact / leading-dot suffix / IPv4 CIDR network
    inline bool hostMatchesEntry(const std::string& host, const std::string& entry) {
        std::string normalized = entry;
        for (char& c : normalized) {
            c = toLowerAscii(c);
        }
        if (normalized.empty() || host.empty()) {
            return false;
        }
        const std::size_t slash = normalized.find('/');
        if (slash != std::string::npos) {
            const std::string addr_part = normalized.substr(0, slash);
            const std::string prefix_part = normalized.substr(slash + 1);
            std::uint32_t prefix = 0;
            for (const char c : prefix_part) {
                if (c < '0' || c > '9') {
                    return false;
                }
                prefix = prefix * 10 + static_cast<std::uint32_t>(c - '0');
                if (prefix > 32) {
                    return false;
                }
            }
            std::uint32_t network = 0;
            std::uint32_t address = 0;
            if (!ipv4ToU32(addr_part, network) || !ipv4ToU32(host, address)) {
                return false;
            }
            const std::uint32_t mask = (prefix == 0) ? 0u : (~0u << (32 - prefix));
            return (network & mask) == (address & mask);
        }
        if (normalized.front() == '.') {
            // A leading dot means a subdomain (naturally label-bounded: "notexample.com"
            // does not match ".example.com")
            return host.size() >= normalized.size() &&
                   host.compare(host.size() - normalized.size(), normalized.size(),
                                normalized) == 0;
        }
        return host == normalized;
    }

    // Whole-table whitelist decision: an empty table means reject all (§5.10 "destinations
    // must be enumerable")
    inline bool hostAllowed(const std::string& url, const std::vector<std::string>& hosts) {
        if (hosts.empty()) {
            return false;
        }
        const std::string host = urlHost(url);
        for (const auto& entry : hosts) {
            if (hostMatchesEntry(host, entry)) {
                return true;
            }
        }
        return false;
    }
}

//==============================================================================
// Callback data structures
//==============================================================================

struct CallbackData {
    std::string* output;
    HttpHeaders* headers;
    std::string* headerOutput;
};

//==============================================================================
// libcurl callbacks
//==============================================================================

size_t WriteCallback(void* contents, size_t size, size_t nmemb, void* userp) {
    size_t totalSize = size * nmemb;
    std::string* output = static_cast<std::string*>(userp);
    output->append(static_cast<char*>(contents), totalSize);
    return totalSize;
}

size_t HeaderCallback(void* contents, size_t size, size_t nmemb, void* userp) {
    size_t totalSize = size * nmemb;
    std::string line(static_cast<char*>(contents), totalSize);

    // Parse the header
    size_t colonPos = line.find(':');
    if (colonPos != std::string::npos) {
        std::string name = line.substr(0, colonPos);
        std::string value = line.substr(colonPos + 1);

        // Trim leading/trailing whitespace and \r\n
        size_t start = value.find_first_not_of(" \t\r\n");
        size_t end = value.find_last_not_of(" \t\r\n");
        if (start != std::string::npos && end != std::string::npos) {
            value = value.substr(start, end - start + 1);
        }

        HttpHeaders* headers = static_cast<HttpHeaders*>(userp);
        (*headers)[name] = value;
    }

    return totalSize;
}

// Redirect / per-connection preflight surface: the redirect target must also pass the
// whitelist (the redirect backstop of the §5.10 SSRF surface — every FOLLOWLOCATION hop
// goes through this guard). Note clientp comes first (the curl_prereq_callback prototype,
// the reverse of the trailing order in the write/header callbacks).
#if LIBCURL_VERSION_NUM >= 0x075500
int prereqHostGuard(void* clientp, char* url, char*, int, int) {
    const auto* hosts = static_cast<const std::vector<std::string>*>(clientp);
    return detail::hostAllowed(url ? url : "", *hosts) ? CURL_PREREQFUNC_OK
                                                       : CURL_PREREQFUNC_ABORT;
}
#endif

//==============================================================================
// RestTemplate implementation
//==============================================================================

class RestTemplate::Impl {
public:
    Impl() : curl_(nullptr) {
        curl_ = curl_easy_init();
    }

    ~Impl() {
        if (curl_) {
            curl_easy_cleanup(curl_);
        }
    }

    HttpResponse request(HttpMethod method, const std::string& url,
                        const HttpEntity* entity,
                        const RequestOptions* options) {

        HttpResponse response;
        response.statusCode = -1;

        if (!curl_) {
            response.error = "CURL not initialized";
            return response;
        }

        // Outbound destination whitelist (§5.10 SSRF surface): a pre-connect decision,
        // refusing to dial at all. Redirects are covered by the CURLOPT_PREREQFUNCTION
        // preflight surface applying the same discipline (below).
        if (!detail::hostAllowed(url, allowedHosts_)) {
            response.error = "destination not allowed by outbound whitelist";
            return response;
        }

        CURLcode code;
        struct curl_slist* headersList = nullptr;
        std::string requestBody;

        // Reset the CURL handle
        curl_easy_reset(curl_);

        // Set the URL
        curl_easy_setopt(curl_, CURLOPT_URL, url.c_str());

        // Apply default headers
        for (const auto& [name, value] : defaultHeaders_) {
            std::string headerLine = name + ": " + value;
            headersList = curl_slist_append(headersList, headerLine.c_str());
        }

        // Apply entity headers
        if (entity) {
            for (const auto& [name, value] : entity->headers) {
                std::string headerLine = name + ": " + value;
                headersList = curl_slist_append(headersList, headerLine.c_str());
            }
            requestBody = entity->body;
        }

        // Set headers
        if (headersList) {
            curl_easy_setopt(curl_, CURLOPT_HTTPHEADER, headersList);
        }

        // Set callbacks
        curl_easy_setopt(curl_, CURLOPT_WRITEFUNCTION, WriteCallback);
        curl_easy_setopt(curl_, CURLOPT_WRITEDATA, &response.body);
        curl_easy_setopt(curl_, CURLOPT_HEADERFUNCTION, HeaderCallback);
        curl_easy_setopt(curl_, CURLOPT_HEADERDATA, &response.headers);

        // Apply options
        const RequestOptions& opts = options ? *options : defaultOptions_;

        // Timeout settings
        curl_easy_setopt(curl_, CURLOPT_TIMEOUT_MS, opts.timeoutMs);
        curl_easy_setopt(curl_, CURLOPT_CONNECTTIMEOUT_MS, opts.connectTimeoutMs);

        // Redirects
        curl_easy_setopt(curl_, CURLOPT_FOLLOWLOCATION, opts.followRedirects ? 1L : 0L);
        curl_easy_setopt(curl_, CURLOPT_MAXREDIRS, opts.maxRedirects);
#if LIBCURL_VERSION_NUM >= 0x075500
        curl_easy_setopt(curl_, CURLOPT_PREREQFUNCTION, prereqHostGuard);
        curl_easy_setopt(curl_, CURLOPT_PREREQDATA, &allowedHosts_);
#else
        // Older curl has no preflight surface: if a whitelist is configured, disable
        // following (an unknowable redirect target means no redirect)
        if (!allowedHosts_.empty()) {
            curl_easy_setopt(curl_, CURLOPT_FOLLOWLOCATION, 0L);
        }
#endif

        // SSL verification
        curl_easy_setopt(curl_, CURLOPT_SSL_VERIFYPEER, opts.verifyPeer ? 1L : 0L);
        curl_easy_setopt(curl_, CURLOPT_SSL_VERIFYHOST, opts.verifyHost ? 2L : 0L);

        // Proxy
        if (!opts.proxy.empty()) {
            curl_easy_setopt(curl_, CURLOPT_PROXY, opts.proxy.c_str());
            if (!opts.proxyUsername.empty()) {
                curl_easy_setopt(curl_, CURLOPT_PROXYUSERNAME, opts.proxyUsername.c_str());
                curl_easy_setopt(curl_, CURLOPT_PROXYPASSWORD, opts.proxyPassword.c_str());
            }
        }

        // User-Agent
        curl_easy_setopt(curl_, CURLOPT_USERAGENT, opts.userAgent.c_str());

        // Set the method
        switch (method) {
            case HttpMethod::GET:
                // GET is the default, no special setting needed
                break;
            case HttpMethod::POST:
                curl_easy_setopt(curl_, CURLOPT_POST, 1L);
                curl_easy_setopt(curl_, CURLOPT_POSTFIELDS, requestBody.c_str());
                curl_easy_setopt(curl_, CURLOPT_POSTFIELDSIZE, requestBody.size());
                break;
            case HttpMethod::PUT:
                curl_easy_setopt(curl_, CURLOPT_CUSTOMREQUEST, "PUT");
                curl_easy_setopt(curl_, CURLOPT_POSTFIELDS, requestBody.c_str());
                curl_easy_setopt(curl_, CURLOPT_POSTFIELDSIZE, requestBody.size());
                break;
            case HttpMethod::DEL:
                curl_easy_setopt(curl_, CURLOPT_CUSTOMREQUEST, "DELETE");
                if (!requestBody.empty()) {
                    curl_easy_setopt(curl_, CURLOPT_POSTFIELDS, requestBody.c_str());
                    curl_easy_setopt(curl_, CURLOPT_POSTFIELDSIZE, requestBody.size());
                }
                break;
            case HttpMethod::PATCH:
                curl_easy_setopt(curl_, CURLOPT_CUSTOMREQUEST, "PATCH");
                curl_easy_setopt(curl_, CURLOPT_POSTFIELDS, requestBody.c_str());
                curl_easy_setopt(curl_, CURLOPT_POSTFIELDSIZE, requestBody.size());
                break;
            case HttpMethod::HEAD:
                curl_easy_setopt(curl_, CURLOPT_NOBODY, 1L);
                break;
            case HttpMethod::OPTIONS:
                curl_easy_setopt(curl_, CURLOPT_CUSTOMREQUEST, "OPTIONS");
                break;
        }

        // Set basic authentication
        if (!basicAuthUsername_.empty()) {
            curl_easy_setopt(curl_, CURLOPT_USERNAME, basicAuthUsername_.c_str());
            curl_easy_setopt(curl_, CURLOPT_PASSWORD, basicAuthPassword_.c_str());
        }

        // Set the Bearer token
        if (!bearerToken_.empty()) {
            std::string authHeader = "Authorization: Bearer " + bearerToken_;
            headersList = curl_slist_append(headersList, authHeader.c_str());
            curl_easy_setopt(curl_, CURLOPT_HTTPHEADER, headersList);
        }

        // Perform the request
        code = curl_easy_perform(curl_);

        // Free the header list
        if (headersList) {
            curl_slist_free_all(headersList);
        }

        // Process the result
        if (code == CURLE_OK) {
            long httpCode = 0;
            curl_easy_getinfo(curl_, CURLINFO_RESPONSE_CODE, &httpCode);
            response.statusCode = static_cast<int>(httpCode);

            // Get Content-Type
            response.contentType = response.getHeader("Content-Type");

            // Get Content-Length
            auto lenStr = response.getHeader("Content-Length");
            if (!lenStr.empty()) {
                try {
                    response.contentLength = std::stoll(lenStr);
                } catch (...) {}
            }

            // Status message
            response.statusMessage = getStatusMessage(response.statusCode);
        } else {
            response.error = curl_easy_strerror(code);
            response.statusCode = -1;
        }

        return response;
    }

    // Configuration methods
    void setTimeout(uint32_t timeoutMs) { defaultOptions_.timeoutMs = timeoutMs; }
    void setConnectTimeout(uint32_t timeoutMs) { defaultOptions_.connectTimeoutMs = timeoutMs; }
    void setDefaultHeader(const std::string& name, const std::string& value) {
        defaultHeaders_[name] = value;
    }
    void setDefaultHeaders(const HttpHeaders& headers) { defaultHeaders_ = headers; }
    void setBasicAuth(const std::string& username, const std::string& password) {
        basicAuthUsername_ = username;
        basicAuthPassword_ = password;
    }
    void setBearerToken(const std::string& token) { bearerToken_ = token; }
    void setProxy(const std::string& proxy) { defaultOptions_.proxy = proxy; }
    void setVerifyPeer(bool verify) { defaultOptions_.verifyPeer = verify; }
    void setVerifyHost(bool verify) { defaultOptions_.verifyHost = verify; }

    void enableConnectionPool(bool enable, size_t maxConnections) {
        // Connection pool configuration (used in the full implementation)
        (void)enable;
        (void)maxConnections;
    }

    void setKeepAlive(bool enable, int idleTimeoutMs) {
        // Keep-Alive configuration
        (void)enable;
        (void)idleTimeoutMs;
    }

private:
    static const char* getStatusMessage(int statusCode) {
        switch (statusCode) {
            case 200: return "OK";
            case 201: return "Created";
            case 202: return "Accepted";
            case 204: return "No Content";
            case 301: return "Moved Permanently";
            case 302: return "Found";
            case 304: return "Not Modified";
            case 400: return "Bad Request";
            case 401: return "Unauthorized";
            case 403: return "Forbidden";
            case 404: return "Not Found";
            case 405: return "Method Not Allowed";
            case 409: return "Conflict";
            case 500: return "Internal Server Error";
            case 502: return "Bad Gateway";
            case 503: return "Service Unavailable";
            default: return "";
        }
    }

    CURL* curl_;
    RequestOptions defaultOptions_;
    HttpHeaders defaultHeaders_;
    std::string basicAuthUsername_;
    std::string basicAuthPassword_;
    std::string bearerToken_;
    std::vector<std::string> allowedHosts_;  // empty = reject all (§5.10); given at builder construction time

public:
    // The whitelist is only given at construction time (§5.10: cannot be added at runtime);
    // this method is reachable only from RestTemplateBuilder::build() (friend surface).
    void applyWhitelist(std::vector<std::string> hosts) {
        allowedHosts_ = std::move(hosts);
    }

    bool destinationAllowed(const std::string& url) const {
        return detail::hostAllowed(url, allowedHosts_);
    }
};

//==============================================================================
// RestTemplate public interface implementation
//==============================================================================

RestTemplate::RestTemplate() : impl_(new Impl()) {}

RestTemplate::~RestTemplate() {
    delete impl_;
}

RestTemplate::RestTemplate(RestTemplate&& other) noexcept
    : impl_(other.impl_) {
    other.impl_ = nullptr;
}

RestTemplate& RestTemplate::operator=(RestTemplate&& other) noexcept {
    if (this != &other) {
        delete impl_;
        impl_ = other.impl_;
        other.impl_ = nullptr;
    }
    return *this;
}

// Synchronous request methods
HttpResponse RestTemplate::get(const std::string& url) {
    return impl_->request(HttpMethod::GET, url, nullptr, nullptr);
}

HttpResponse RestTemplate::get(const std::string& url, const RequestOptions& options) {
    return impl_->request(HttpMethod::GET, url, nullptr, &options);
}

HttpResponse RestTemplate::get(const std::string& url, const HttpHeaders& headers) {
    HttpEntity entity;
    entity.headers = headers;
    return impl_->request(HttpMethod::GET, url, &entity, nullptr);
}

HttpResponse RestTemplate::post(const std::string& url, const std::string& body) {
    HttpEntity entity;
    entity.body = body;
    entity.setContentType("text/plain");
    return impl_->request(HttpMethod::POST, url, &entity, nullptr);
}

HttpResponse RestTemplate::post(const std::string& url, const std::string& body,
                               const std::string& contentType) {
    HttpEntity entity;
    entity.body = body;
    entity.setContentType(contentType);
    return impl_->request(HttpMethod::POST, url, &entity, nullptr);
}

HttpResponse RestTemplate::post(const std::string& url, const HttpEntity& entity) {
    return impl_->request(HttpMethod::POST, url, &entity, nullptr);
}

HttpResponse RestTemplate::post(const std::string& url, const HttpEntity& entity,
                               const RequestOptions& options) {
    return impl_->request(HttpMethod::POST, url, &entity, &options);
}

HttpResponse RestTemplate::put(const std::string& url, const std::string& body) {
    HttpEntity entity;
    entity.body = body;
    entity.setContentType("text/plain");
    return impl_->request(HttpMethod::PUT, url, &entity, nullptr);
}

HttpResponse RestTemplate::put(const std::string& url, const HttpEntity& entity) {
    return impl_->request(HttpMethod::PUT, url, &entity, nullptr);
}

HttpResponse RestTemplate::delete_(const std::string& url) {
    return impl_->request(HttpMethod::DEL, url, nullptr, nullptr);
}

HttpResponse RestTemplate::delete_(const std::string& url, const std::string& body) {
    HttpEntity entity;
    entity.body = body;
    return impl_->request(HttpMethod::DEL, url, &entity, nullptr);
}

HttpResponse RestTemplate::patch(const std::string& url, const std::string& body) {
    HttpEntity entity;
    entity.body = body;
    entity.setContentType("application/json");
    return impl_->request(HttpMethod::PATCH, url, &entity, nullptr);
}

HttpResponse RestTemplate::patch(const std::string& url, const HttpEntity& entity) {
    return impl_->request(HttpMethod::PATCH, url, &entity, nullptr);
}

HttpResponse RestTemplate::head(const std::string& url) {
    return impl_->request(HttpMethod::HEAD, url, nullptr, nullptr);
}

HttpResponse RestTemplate::options(const std::string& url) {
    return impl_->request(HttpMethod::OPTIONS, url, nullptr, nullptr);
}

HttpResponse RestTemplate::request(HttpMethod method, const std::string& url) {
    return impl_->request(method, url, nullptr, nullptr);
}

HttpResponse RestTemplate::request(HttpMethod method, const std::string& url,
                                   const HttpEntity& entity) {
    return impl_->request(method, url, &entity, nullptr);
}

HttpResponse RestTemplate::request(HttpMethod method, const std::string& url,
                                   const HttpEntity& entity,
                                   const RequestOptions& options) {
    return impl_->request(method, url, &entity, &options);
}

// Asynchronous request methods
std::future<HttpResponse> RestTemplate::getAsync(const std::string& url) {
    return std::async(std::launch::async, [this, url]() {
        return get(url);
    });
}

std::future<HttpResponse> RestTemplate::postAsync(const std::string& url,
                                                  const std::string& body) {
    return std::async(std::launch::async, [this, url, body]() {
        return post(url, body);
    });
}

std::future<HttpResponse> RestTemplate::postAsync(const std::string& url,
                                                  const HttpEntity& entity) {
    return std::async(std::launch::async, [this, url, entity]() {
        return post(url, entity);
    });
}

void RestTemplate::getAsync(const std::string& url, Callback callback) {
    std::thread([this, url, callback]() {
        callback(get(url));
    }).detach();
}

void RestTemplate::postAsync(const std::string& url, const std::string& body,
                            Callback callback) {
    std::thread([this, url, body, callback]() {
        callback(post(url, body));
    }).detach();
}

// JSON convenience methods
HttpResponse RestTemplate::postForJson(const std::string& url,
                                       const std::string& jsonBody) {
    HttpEntity entity;
    entity.body = jsonBody;
    entity.setContentType("application/json");
    return impl_->request(HttpMethod::POST, url, &entity, nullptr);
}

HttpResponse RestTemplate::putForJson(const std::string& url,
                                      const std::string& jsonBody) {
    HttpEntity entity;
    entity.body = jsonBody;
    entity.setContentType("application/json");
    return impl_->request(HttpMethod::PUT, url, &entity, nullptr);
}

// Form convenience methods
HttpResponse RestTemplate::postForForm(
    const std::string& url,
    const std::map<std::string, std::string>& formData) {

    std::string formBody = buildQueryString(formData);
    HttpEntity entity;
    entity.body = formBody;
    entity.setContentType("application/x-www-form-urlencoded");
    return impl_->request(HttpMethod::POST, url, &entity, nullptr);
}

// Configuration methods
void RestTemplate::setTimeout(uint32_t timeoutMs) {
    impl_->setTimeout(timeoutMs);
}

void RestTemplate::setDefaultHeader(const std::string& name, const std::string& value) {
    impl_->setDefaultHeader(name, value);
}

void RestTemplate::setDefaultHeaders(const HttpHeaders& headers) {
    impl_->setDefaultHeaders(headers);
}

void RestTemplate::setBasicAuth(const std::string& username, const std::string& password) {
    impl_->setBasicAuth(username, password);
}

void RestTemplate::setBearerToken(const std::string& token) {
    impl_->setBearerToken(token);
}

void RestTemplate::setProxy(const std::string& proxy) {
    impl_->setProxy(proxy);
}

void RestTemplate::setVerifyPeer(bool verify) {
    impl_->setVerifyPeer(verify);
}

void RestTemplate::setVerifyHost(bool verify) {
    impl_->setVerifyHost(verify);
}

void RestTemplate::enableConnectionPool(bool enable, size_t maxConnections) {
    impl_->enableConnectionPool(enable, maxConnections);
}

void RestTemplate::setKeepAlive(bool enable, int idleTimeoutMs) {
    impl_->setKeepAlive(enable, idleTimeoutMs);
}

// Outbound destination whitelist (§5.10: the decision surface is public for preflight,
// the configuration surface is builder-only)
bool RestTemplate::destinationAllowed(const std::string& url) const {
    return impl_->destinationAllowed(url);
}

void RestTemplate::applyWhitelist(std::vector<std::string> hosts) {
    impl_->applyWhitelist(std::move(hosts));
}

std::string RestTemplate::hostOf(const std::string& url) {
    return detail::urlHost(url);
}

// Utility methods
std::string RestTemplate::encodeUrl(const std::string& url) {
    return detail::urlEncode(url);
}

std::string RestTemplate::encodeParam(const std::string& param) {
    return detail::urlEncode(param);
}

std::string RestTemplate::buildQueryString(
    const std::map<std::string, std::string>& params) {

    std::ostringstream oss;
    bool first = true;

    for (const auto& [key, value] : params) {
        if (!first) oss << "&";
        oss << detail::urlEncode(key) << "=" << detail::urlEncode(value);
        first = false;
    }

    return oss.str();
}

//==============================================================================
// RestTemplateBuilder implementation
//==============================================================================

RestTemplateBuilder::RestTemplateBuilder() = default;

RestTemplateBuilder& RestTemplateBuilder::timeout(uint32_t timeoutMs) {
    config_.timeoutMs = timeoutMs;
    return *this;
}

RestTemplateBuilder& RestTemplateBuilder::connectTimeout(uint32_t timeoutMs) {
    config_.connectTimeoutMs = timeoutMs;
    return *this;
}

RestTemplateBuilder& RestTemplateBuilder::followRedirects(bool follow) {
    config_.followRedirects = follow;
    return *this;
}

RestTemplateBuilder& RestTemplateBuilder::maxRedirects(int max) {
    config_.maxRedirects = max;
    return *this;
}

RestTemplateBuilder& RestTemplateBuilder::verifyPeer(bool verify) {
    config_.verifyPeer = verify;
    return *this;
}

RestTemplateBuilder& RestTemplateBuilder::verifyHost(bool verify) {
    config_.verifyHost = verify;
    return *this;
}

RestTemplateBuilder& RestTemplateBuilder::proxy(const std::string& proxy) {
    config_.proxy = proxy;
    return *this;
}

RestTemplateBuilder& RestTemplateBuilder::basicAuth(const std::string& username,
                                                     const std::string& password) {
    config_.basicAuthUsername = username;
    config_.basicAuthPassword = password;
    return *this;
}

RestTemplateBuilder& RestTemplateBuilder::bearerToken(const std::string& token) {
    config_.bearerToken = token;
    return *this;
}

RestTemplateBuilder& RestTemplateBuilder::defaultHeader(const std::string& name,
                                                        const std::string& value) {
    config_.defaultHeaders[name] = value;
    return *this;
}

RestTemplateBuilder& RestTemplateBuilder::connectionPool(size_t maxConnections) {
    config_.enableConnectionPool = true;
    config_.maxConnections = maxConnections;
    return *this;
}

RestTemplateBuilder& RestTemplateBuilder::keepAlive(bool enable, int idleTimeoutMs) {
    config_.keepAlive = enable;
    config_.keepAliveIdleTimeoutMs = idleTimeoutMs;
    return *this;
}

RestTemplateBuilder& RestTemplateBuilder::allowHost(const std::string& entry) {
    config_.allowedHosts.push_back(entry);
    return *this;
}

RestTemplateBuilder& RestTemplateBuilder::allowHosts(
    const std::vector<std::string>& entries) {
    for (const auto& entry : entries) {
        config_.allowedHosts.push_back(entry);
    }
    return *this;
}

RestTemplate RestTemplateBuilder::build() const {
    RestTemplate client;

    // The whitelist comes before all other configuration (§5.10 SSRF surface: sealed
    // at construction time, cannot be appended at runtime)
    client.applyWhitelist(config_.allowedHosts);

    // Apply configuration
    client.setTimeout(config_.timeoutMs);

    for (const auto& [name, value] : config_.defaultHeaders) {
        client.setDefaultHeader(name, value);
    }

    if (!config_.basicAuthUsername.empty()) {
        client.setBasicAuth(config_.basicAuthUsername, config_.basicAuthPassword);
    }

    if (!config_.bearerToken.empty()) {
        client.setBearerToken(config_.bearerToken);
    }

    if (!config_.proxy.empty()) {
        client.setProxy(config_.proxy);
    }

    client.setVerifyPeer(config_.verifyPeer);
    client.setVerifyHost(config_.verifyHost);

    if (config_.enableConnectionPool) {
        client.enableConnectionPool(true, config_.maxConnections);
    }

    client.setKeepAlive(config_.keepAlive, config_.keepAliveIdleTimeoutMs);

    return client;
}

} // namespace http
} // namespace net
} // namespace apollo
