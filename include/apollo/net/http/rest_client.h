#pragma once
//
// Outbound HTTP client (net-abstraction §5.10 rulings ①④, delivered
// 2026-10-12):
//   ① curl enters vcpkg, rest_client becomes a real implementation — the
//     APOLLO_CURL_STUB stub path is deleted;
//   ④ destination whitelist (SSRF surface): outbound targets must be inside
//     the whitelist fixed at build time (RestTemplateBuilder::allowHost /
//     allowHosts, not appendable at runtime); unconfigured = reject all —
//     "script-initiated outbound targets must be enumerable". Entry forms:
//     exact hostname (api.example.com) / leading-dot suffix (.example.com =
//     its subdomains) / IPv4 CIDR range (10.0.0.0/8). The match target is
//     the URL's literal host (port and userinfo stripped, lowercased); every
//     redirect hop re-applies the same guard
//     (CURLOPT_PREREQFUNCTION, a cross-whitelist hop is cut off).
//   (Ruling ③: sync APIs forbid direct calls on script threads — async
//     handover belongs to the scripting-lua §8 batch; this surface keeps
//     sync semantics in the same family as SQL/Redis. Ruling ② — the Drogon
//     alternative branch — was deleted.)

#include <string>
#include <functional>
#include <memory>
#include <map>
#include <vector>
#include <future>

namespace apollo {
namespace net {
namespace http {

//==============================================================================
// HTTP method enum
//==============================================================================

// The DELETE member does not carry winnt.h's DELETE macro name (on Windows
// it comes defined (0x00010000L) via the winsock2.h chain, and the
// preprocessor rewrites same-named source text — any include order that
// pulls in windows.h blows up); wire semantics keep the "DELETE" literal
// via toString.
enum class HttpMethod {
    GET,
    POST,
    PUT,
    DEL,
    PATCH,
    HEAD,
    OPTIONS
};

inline const char* toString(HttpMethod method) {
    switch (method) {
        case HttpMethod::GET: return "GET";
        case HttpMethod::POST: return "POST";
        case HttpMethod::PUT: return "PUT";
        case HttpMethod::DEL: return "DELETE";
        case HttpMethod::PATCH: return "PATCH";
        case HttpMethod::HEAD: return "HEAD";
        case HttpMethod::OPTIONS: return "OPTIONS";
    }
    return "UNKNOWN";
}

//==============================================================================
// HTTP headers
//==============================================================================

using HttpHeaders = std::map<std::string, std::string>;

//==============================================================================
// HTTP response
//==============================================================================

struct HttpResponse {
    int statusCode = 0;              // status code (200, 404, etc.)
    std::string statusMessage;       // status message (OK, Not Found, etc.)
    HttpHeaders headers;             // response headers
    std::string body;                // response body
    std::string contentType;         // Content-Type
    int64_t contentLength = -1;      // Content-Length
    std::string error;               // error message (if any)

    // Convenience methods
    bool isOk() const { return statusCode >= 200 && statusCode < 300; }
    bool isClientError() const { return statusCode >= 400 && statusCode < 500; }
    bool isServerError() const { return statusCode >= 500 && statusCode < 600; }

    // Header access
    std::string getHeader(const std::string& name) const {
        auto it = headers.find(name);
        return it != headers.end() ? it->second : "";
    }

    bool hasHeader(const std::string& name) const {
        return headers.find(name) != headers.end();
    }
};

//==============================================================================
// HTTP request entity
//==============================================================================

struct HttpEntity {
    std::string body;                // request body
    HttpHeaders headers;             // request headers

    // Set Content-Type
    HttpEntity& setContentType(const std::string& contentType) {
        headers["Content-Type"] = contentType;
        return *this;
    }

    // Set other headers
    HttpEntity& setHeader(const std::string& name, const std::string& value) {
        headers[name] = value;
        return *this;
    }
};

//==============================================================================
// Request options
//==============================================================================

struct RequestOptions {
    uint32_t timeoutMs = 30000;         // request timeout (30 s)
    uint32_t connectTimeoutMs = 10000;  // connect timeout (10 s)
    bool followRedirects = true;        // follow redirects
    int maxRedirects = 5;               // maximum redirect count
    bool verifyPeer = true;             // verify the SSL certificate
    bool verifyHost = true;             // verify the SSL hostname
    std::string proxy;                  // proxy address (http://proxy:port)
    std::string proxyUsername;          // proxy username
    std::string proxyPassword;          // proxy password
    std::string userAgent = "ApolloHttpClient/1.0";  // User-Agent
};

//==============================================================================
// RestTemplate - an HTTP client in the style of Spring's RestTemplate
//==============================================================================

class RestTemplate {
public:
    RestTemplate();
    ~RestTemplate();

    // No copy; move allowed
    RestTemplate(const RestTemplate&) = delete;
    RestTemplate& operator=(const RestTemplate&) = delete;
    RestTemplate(RestTemplate&&) noexcept;
    RestTemplate& operator=(RestTemplate&&) noexcept;

    //==========================================================================
    // Synchronous request methods
    //==========================================================================

    // GET request
    HttpResponse get(const std::string& url);
    HttpResponse get(const std::string& url, const RequestOptions& options);
    HttpResponse get(const std::string& url, const HttpHeaders& headers);

    // POST request (string body)
    HttpResponse post(const std::string& url, const std::string& body);
    HttpResponse post(const std::string& url, const std::string& body,
                      const std::string& contentType);
    HttpResponse post(const std::string& url, const HttpEntity& entity);
    HttpResponse post(const std::string& url, const HttpEntity& entity,
                      const RequestOptions& options);

    // PUT request
    HttpResponse put(const std::string& url, const std::string& body);
    HttpResponse put(const std::string& url, const HttpEntity& entity);

    // DELETE request
    HttpResponse delete_(const std::string& url);
    HttpResponse delete_(const std::string& url, const std::string& body);

    // PATCH request
    HttpResponse patch(const std::string& url, const std::string& body);
    HttpResponse patch(const std::string& url, const HttpEntity& entity);

    // HEAD request
    HttpResponse head(const std::string& url);

    // OPTIONS request
    HttpResponse options(const std::string& url);

    // Generic request method
    HttpResponse request(HttpMethod method, const std::string& url);
    HttpResponse request(HttpMethod method, const std::string& url,
                        const HttpEntity& entity);
    HttpResponse request(HttpMethod method, const std::string& url,
                        const HttpEntity& entity, const RequestOptions& options);

    //==========================================================================
    // Asynchronous request methods
    //==========================================================================

    using Callback = std::function<void(const HttpResponse&)>;

    std::future<HttpResponse> getAsync(const std::string& url);
    std::future<HttpResponse> postAsync(const std::string& url, const std::string& body);
    std::future<HttpResponse> postAsync(const std::string& url, const HttpEntity& entity);

    void getAsync(const std::string& url, Callback callback);
    void postAsync(const std::string& url, const std::string& body, Callback callback);

    //==========================================================================
    // Convenience methods - JSON
    //==========================================================================

    // Send a JSON request
    HttpResponse postForJson(const std::string& url, const std::string& jsonBody);
    HttpResponse putForJson(const std::string& url, const std::string& jsonBody);

    // Fetch and parse as JSON
    template<typename T>
    T getForObject(const std::string& url);

    // Send an object as JSON
    template<typename T>
    HttpResponse postForObject(const std::string& url, const T& obj);

    //==========================================================================
    // Convenience methods - form
    //==========================================================================

    // Send form data
    HttpResponse postForForm(const std::string& url,
                            const std::map<std::string, std::string>& formData);

    //==========================================================================
    // Configuration methods
    //==========================================================================

    // Set the default timeout
    void setTimeout(uint32_t timeoutMs);

    // Set a default request header
    void setDefaultHeader(const std::string& name, const std::string& value);
    void setDefaultHeaders(const HttpHeaders& headers);

    // Set basic auth
    void setBasicAuth(const std::string& username, const std::string& password);

    // Set a Bearer token
    void setBearerToken(const std::string& token);

    // Set the proxy
    void setProxy(const std::string& proxy);

    // Set SSL verification
    void setVerifyPeer(bool verify);
    void setVerifyHost(bool verify);

    //==========================================================================
    // Connection pool management
    //==========================================================================

    // Enable the connection pool
    void enableConnectionPool(bool enable = true, size_t maxConnections = 10);

    // Set Keep-Alive
    void setKeepAlive(bool enable, int idleTimeoutMs = 60000);

    //==========================================================================
    // Outbound destination whitelist (§5.10: configured on
    // RestTemplateBuilder, not appendable at runtime)
    //==========================================================================

    // Is the URL inside the whitelist? (unconfigured = always false; shared
    // by tests and preflight)
    bool destinationAllowed(const std::string& url) const;

    // Extract the URL's literal host (for whitelist assembly; strips
    // scheme/userinfo/port, lowercases)
    static std::string hostOf(const std::string& url);

    //==========================================================================
    // Utility methods
    //==========================================================================

    // URL-encode
    static std::string encodeUrl(const std::string& url);

    // URL-encode a parameter
    static std::string encodeParam(const std::string& param);

    // Build a query string
    static std::string buildQueryString(
        const std::map<std::string, std::string>& params);

    // Parse a JSON response (needs a JSON library)
    template<typename T>
    static T parseJson(const std::string& json);

    // Serialize an object to JSON
    template<typename T>
    static std::string toJson(const T& obj);

private:
    class Impl;
    Impl* impl_;

    // Whitelist handover seam: reachable only from RestTemplateBuilder::build()
    // (§5.10: not appendable at runtime)
    friend class RestTemplateBuilder;
    void applyWhitelist(std::vector<std::string> hosts);
};

//==============================================================================
// RestTemplateBuilder - builder pattern
//==============================================================================

class RestTemplateBuilder {
public:
    RestTemplateBuilder();

    // Chained configuration
    RestTemplateBuilder& timeout(uint32_t timeoutMs);
    RestTemplateBuilder& connectTimeout(uint32_t timeoutMs);
    RestTemplateBuilder& followRedirects(bool follow);
    RestTemplateBuilder& maxRedirects(int max);
    RestTemplateBuilder& verifyPeer(bool verify);
    RestTemplateBuilder& verifyHost(bool verify);
    RestTemplateBuilder& proxy(const std::string& proxy);
    RestTemplateBuilder& basicAuth(const std::string& username,
                                  const std::string& password);
    RestTemplateBuilder& bearerToken(const std::string& token);
    RestTemplateBuilder& defaultHeader(const std::string& name,
                                      const std::string& value);
    RestTemplateBuilder& connectionPool(size_t maxConnections);
    RestTemplateBuilder& keepAlive(bool enable, int idleTimeoutMs = 60000);

    // Append outbound destination whitelist entries (closed at build time —
    // not appendable at runtime after build(), §5.10). Entry forms: exact
    // hostname / leading-dot suffix (.example.com = its subdomains) / IPv4
    // CIDR range. Unconfigured = reject all outbound.
    RestTemplateBuilder& allowHost(const std::string& entry);
    RestTemplateBuilder& allowHosts(const std::vector<std::string>& entries);

    // Build
    RestTemplate build() const;

private:
    struct Config {
        uint32_t timeoutMs = 30000;
        uint32_t connectTimeoutMs = 10000;
        bool followRedirects = true;
        int maxRedirects = 5;
        bool verifyPeer = true;
        bool verifyHost = true;
        std::string proxy;
        std::string basicAuthUsername;
        std::string basicAuthPassword;
        std::string bearerToken;
        HttpHeaders defaultHeaders;
        bool enableConnectionPool = true;
        size_t maxConnections = 10;
        bool keepAlive = true;
        int keepAliveIdleTimeoutMs = 60000;
        std::vector<std::string> allowedHosts;
    } config_;

    friend class RestTemplate;
};

//==============================================================================
// Convenience global functions (§5.10 whitelist stance note: an unconfigured
// whitelist = reject all outbound — this shortcut group always rejects; in
// production, configure destinations on RestTemplateBuilder and instantiate)
//==============================================================================

// Quick GET request
inline HttpResponse httpGet(const std::string& url) {
    RestTemplate client;
    return client.get(url);
}

// Quick POST JSON
inline HttpResponse httpPostJson(const std::string& url, const std::string& json) {
    RestTemplate client;
    return client.postForJson(url, json);
}

// Quick POST form
inline HttpResponse httpPostForm(const std::string& url,
                                const std::map<std::string, std::string>& form) {
    RestTemplate client;
    return client.postForForm(url, form);
}

} // namespace http
} // namespace net
} // namespace apollo
