#pragma once

#include <string>
#include <unordered_map>
#include <functional>
#include <memory>
#include <vector>
#include <map>
#include <sstream>
#include <cctype>
#include <cstdint>

namespace apollo {
namespace net {
namespace http {

//==============================================================================
// HTTP methods
//==============================================================================

enum class Method {
    Get,
    Head,
    Post,
    Put,
    Delete,
    Connect,
    Options,
    Trace,
    Patch
};

inline const char* toString(Method method) {
    switch (method) {
        case Method::Get:     return "GET";
        case Method::Head:    return "HEAD";
        case Method::Post:    return "POST";
        case Method::Put:     return "PUT";
        case Method::Delete:  return "DELETE";
        case Method::Connect: return "CONNECT";
        case Method::Options: return "OPTIONS";
        case Method::Trace:   return "TRACE";
        case Method::Patch:   return "PATCH";
    }
    return "UNKNOWN";
}

inline Method fromString(const std::string& method) {
    if (method == "GET")     return Method::Get;
    if (method == "HEAD")    return Method::Head;
    if (method == "POST")    return Method::Post;
    if (method == "PUT")     return Method::Put;
    if (method == "DELETE")  return Method::Delete;
    if (method == "CONNECT") return Method::Connect;
    if (method == "OPTIONS") return Method::Options;
    if (method == "TRACE")   return Method::Trace;
    if (method == "PATCH")   return Method::Patch;
    return Method::Get;
}

//==============================================================================
// HTTP status codes
//==============================================================================

enum class StatusCode {
    // 1xx Informational
    Continue = 100,
    SwitchingProtocols = 101,
    Processing = 102,

    // 2xx Success
    OK = 200,
    Created = 201,
    Accepted = 202,
    NonAuthoritativeInformation = 203,
    NoContent = 204,
    ResetContent = 205,
    PartialContent = 206,

    // 3xx Redirection
    MultipleChoices = 300,
    MovedPermanently = 301,
    Found = 302,
    SeeOther = 303,
    NotModified = 304,
    UseProxy = 305,
    TemporaryRedirect = 307,
    PermanentRedirect = 308,

    // 4xx Client Error
    BadRequest = 400,
    Unauthorized = 401,
    PaymentRequired = 402,
    Forbidden = 403,
    NotFound = 404,
    MethodNotAllowed = 405,
    NotAcceptable = 406,
    ProxyAuthenticationRequired = 407,
    RequestTimeout = 408,
    Conflict = 409,
    Gone = 410,
    LengthRequired = 411,
    PreconditionFailed = 412,
    PayloadTooLarge = 413,
    URITooLong = 414,
    UnsupportedMediaType = 415,
    RangeNotSatisfiable = 416,
    ExpectationFailed = 417,
    ImATeapot = 418,
    UnprocessableEntity = 422,
    TooManyRequests = 429,

    // 5xx Server Error
    InternalServerError = 500,
    NotImplemented = 501,
    BadGateway = 502,
    ServiceUnavailable = 503,
    GatewayTimeout = 504,
    HTTPVersionNotSupported = 505
};

inline const char* toString(StatusCode status) {
    switch (status) {
        case StatusCode::OK: return "OK";
        case StatusCode::Created: return "Created";
        case StatusCode::Accepted: return "Accepted";
        case StatusCode::NoContent: return "No Content";
        case StatusCode::MovedPermanently: return "Moved Permanently";
        case StatusCode::Found: return "Found";
        case StatusCode::NotFound: return "Not Found";
        case StatusCode::BadRequest: return "Bad Request";
        case StatusCode::Unauthorized: return "Unauthorized";
        case StatusCode::Forbidden: return "Forbidden";
        case StatusCode::MethodNotAllowed: return "Method Not Allowed";
        case StatusCode::RequestTimeout: return "Request Timeout";
        case StatusCode::Conflict: return "Conflict";
        case StatusCode::Gone: return "Gone";
        case StatusCode::TooManyRequests: return "Too Many Requests";
        case StatusCode::InternalServerError: return "Internal Server Error";
        case StatusCode::NotImplemented: return "Not Implemented";
        case StatusCode::ServiceUnavailable: return "Service Unavailable";
        case StatusCode::BadGateway: return "Bad Gateway";
        case StatusCode::GatewayTimeout: return "Gateway Timeout";
        default: return "Unknown";
    }
}

inline int toInt(StatusCode status) {
    return static_cast<int>(status);
}

//==============================================================================
// HTTP version
//==============================================================================

struct Version {
    uint8_t major = 1;
    uint8_t minor = 1;

    std::string toString() const {
        return "HTTP/" + std::to_string(major) + "." + std::to_string(minor);
    }

    static Version HTTP_1_0() { return {1, 0}; }
    static Version HTTP_1_1() { return {1, 1}; }
    static Version HTTP_2_0() { return {2, 0}; }
};

//==============================================================================
// HTTP headers
//==============================================================================

struct Headers {
private:
    // Case-insensitive hash and equality
    struct StringHashIgnoreCase {
        size_t operator()(const std::string& key) const {
            size_t hash = 0;
            for (char c : key) {
                hash = hash * 31 + std::tolower(static_cast<unsigned char>(c));
            }
            return hash;
        }
    };

    struct StringEqualIgnoreCase {
        bool operator()(const std::string& a, const std::string& b) const {
            if (a.size() != b.size()) return false;
            for (size_t i = 0; i < a.size(); ++i) {
                if (std::tolower(static_cast<unsigned char>(a[i])) !=
                    std::tolower(static_cast<unsigned char>(b[i]))) {
                    return false;
                }
            }
            return true;
        }
    };

public:
    using Map = std::unordered_map<std::string, std::string, StringHashIgnoreCase, StringEqualIgnoreCase>;

    Map headers;

    void set(const std::string& key, const std::string& value) {
        headers[key] = value;
    }

    std::string get(const std::string& key, const std::string& defaultValue = "") const {
        auto it = headers.find(key);
        return it != headers.end() ? it->second : defaultValue;
    }

    bool has(const std::string& key) const {
        return headers.find(key) != headers.end();
    }

    void remove(const std::string& key) {
        headers.erase(key);
    }

    void clear() {
        headers.clear();
    }

    size_t size() const {
        return headers.size();
    }

    bool empty() const {
        return headers.empty();
    }

    Map::const_iterator begin() const { return headers.begin(); }
    Map::const_iterator end() const { return headers.end(); }

    // Common header helpers
    std::string contentType() const { return get("Content-Type"); }
    void setContentType(const std::string& type) { set("Content-Type", type); }

    int64_t contentLength() const {
        auto len = get("Content-Length");
        if (len.empty()) return -1;
        try {
            return std::stoll(len);
        } catch (const std::exception&) {
            return -1;  // garbage Content-Length: treat as no body (audit P1#7)
        }
    }
    void setContentLength(int64_t len) { set("Content-Length", std::to_string(len)); }

    std::string transferEncoding() const { return get("Transfer-Encoding"); }
    void setTransferEncoding(const std::string& encoding) { set("Transfer-Encoding", encoding); }

    std::string connection() const { return get("Connection"); }
    void setConnection(const std::string& value) { set("Connection", value); }

    std::string host() const { return get("Host"); }
    void setHost(const std::string& value) { set("Host", value); }

    std::string userAgent() const { return get("User-Agent"); }
    void setUserAgent(const std::string& value) { set("User-Agent", value); }
};

//==============================================================================
// HTTP request
//==============================================================================

struct Request {
    Method method = Method::Get;
    std::string uri;
    Version version = Version::HTTP_1_1();
    Headers headers;
    std::string body;

    // Parsed query parameters
    std::unordered_map<std::string, std::string> queryParams;

    // Path parameters (for route matching)
    std::unordered_map<std::string, std::string> pathParams;

    // Client info
    std::string remoteAddress;
    uint16_t remotePort = 0;

    Request() = default;

    // Get the full URL
    std::string fullPath() const {
        if (queryParams.empty()) {
            return uri;
        }
        std::string path = uri;
        path += "?";
        bool first = true;
        for (const auto& [key, value] : queryParams) {
            if (!first) path += "&";
            path += key + "=" + value;
            first = false;
        }
        return path;
    }

    // Get a query parameter
    std::string getQuery(const std::string& key, const std::string& defaultValue = "") const {
        auto it = queryParams.find(key);
        return it != queryParams.end() ? it->second : defaultValue;
    }

    int64_t getQueryAsInt(const std::string& key, int64_t defaultValue = 0) const {
        auto val = getQuery(key);
        return val.empty() ? defaultValue : std::stoll(val);
    }

    bool hasQuery(const std::string& key) const {
        return queryParams.find(key) != queryParams.end();
    }

    // Keep the connection
    bool shouldKeepAlive() const {
        auto conn = headers.connection();
        return conn.empty() || conn == "keep-alive";
    }
};

//==============================================================================
// HTTP response
//==============================================================================

struct Response {
    StatusCode status = StatusCode::OK;
    Version version = Version::HTTP_1_1();
    Headers headers;
    std::string body;

    Response() = default;

    Response(StatusCode code, const std::string& body = "")
        : status(code), body(body) {}

    // Set the response body
    void setBody(const std::string& content, const std::string& contentType = "text/plain") {
        body = content;
        headers.setContentType(contentType);
        headers.setContentLength(body.size());
    }

    // Set a JSON response
    void setJson(const std::string& json) {
        setBody(json, "application/json");
    }

    // Set an HTML response
    void setHtml(const std::string& html) {
        setBody(html, "text/html");
    }

    // Redirect
    void redirect(const std::string& url, StatusCode code = StatusCode::Found) {
        status = code;
        headers.set("Location", url);
    }

    // Serialize to an HTTP response string
    std::string toString() const {
        std::ostringstream oss;

        // Status line
        oss << version.toString() << " " << static_cast<int>(status)
            << " " << ::apollo::net::http::toString(status) << "\r\n";

        // Headers
        for (const auto& [key, value] : headers.headers) {
            oss << key << ": " << value << "\r\n";
        }

        // Blank line
        oss << "\r\n";

        // Message body
        oss << body;

        return oss.str();
    }

    // Create common responses
    static Response ok(const std::string& body = "") {
        Response resp(StatusCode::OK, body);
        if (!body.empty()) {
            resp.headers.setContentLength(body.size());
        }
        return resp;
    }

    static Response notFound(const std::string& body = "Not Found") {
        Response resp(StatusCode::NotFound, body);
        resp.headers.setContentLength(body.size());
        return resp;
    }

    static Response badRequest(const std::string& body = "Bad Request") {
        Response resp(StatusCode::BadRequest, body);
        resp.headers.setContentLength(body.size());
        return resp;
    }

    static Response serverError(const std::string& body = "Internal Server Error") {
        Response resp(StatusCode::InternalServerError, body);
        resp.headers.setContentLength(body.size());
        return resp;
    }

    static Response json(const std::string& json) {
        Response resp(StatusCode::OK, json);
        resp.headers.setContentType("application/json");
        resp.headers.setContentLength(json.size());
        return resp;
    }
};

//==============================================================================
// HTTP request parser
//==============================================================================

class RequestParser {
public:
    // Request body cap (audit C2): a declared body length over this value is
    // a 413 rejection surface (the connection layer answers PayloadTooLarge
    // and disconnects), never an unbounded buffer (the old uncapped form
    // could OOM)
    static constexpr size_t kMaxBodySize = 16 * 1024 * 1024;

    // Parse an HTTP request. bodyTooLarge (nullable out param): true = the
    // declared Content-Length exceeds the cap — the caller must answer 413
    // and disconnect instead of waiting for more data (the only "reject"
    // shape of a false return; the old protocol-confusion + OOM surface)
    static bool parse(const std::string& data, Request& request, size_t& bytesConsumed,
                      bool* bodyTooLarge = nullptr) {
        bytesConsumed = 0;
        request = Request();
        if (bodyTooLarge) {
            *bodyTooLarge = false;
        }

        std::istringstream iss(data);
        std::string line;

        // Parse the request line
        if (!std::getline(iss, line)) {
            return false; // incomplete
        }

        // Strip \r
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }

        size_t pos = 0;
        size_t end;

        // Method
        end = line.find(' ', pos);
        if (end == std::string::npos) return false;
        request.method = fromString(line.substr(pos, end - pos));
        pos = end + 1;

        // URI
        end = line.find(' ', pos);
        if (end == std::string::npos) return false;
        request.uri = line.substr(pos, end - pos);
        pos = end + 1;

        // Version
        request.version.major = 1;
        request.version.minor = 1;

        // Parse query parameters
        size_t queryPos = request.uri.find('?');
        if (queryPos != std::string::npos) {
            std::string queryString = request.uri.substr(queryPos + 1);
            request.uri = request.uri.substr(0, queryPos);
            parseQuery(queryString, request.queryParams);
        }

        bytesConsumed += line.size() + 2; // +2 for \r\n

        // Parse headers
        bool headersComplete = false;
        int64_t contentLength = -1;

        while (std::getline(iss, line)) {
            // Strip \r before counting bytes: getline consumes the \n but the
            // \r stays in the line; counting +line.size()+2 first would count
            // the \r twice (line.size() already includes \r, plus the \r\n),
            // overcounting each header line by 1 → bytesConsumed runs past the
            // end → substr throws out_of_range.
            // (Exposed by the audit P1#7 round-trip test)
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            bytesConsumed += line.size() + 2;

            // A blank line ends the headers
            if (line.empty()) {
                headersComplete = true;
                break;
            }

            // Header field
            size_t colonPos = line.find(':');
            if (colonPos != std::string::npos) {
                std::string key = line.substr(0, colonPos);
                std::string value = line.substr(colonPos + 1);

                // Trim leading/trailing whitespace
                size_t start = value.find_first_not_of(" \t");
                size_t end2 = value.find_last_not_of(" \t");
                if (start != std::string::npos && end2 != std::string::npos) {
                    value = value.substr(start, end2 - start + 1);
                }

                request.headers.set(key, value);

                if (key == "Content-Length") {
                    try {
                        contentLength = std::stoll(value);
                    } catch (const std::exception&) {
                        contentLength = -1;  // garbage Content-Length: treat as no body
                    }
                    if (contentLength < 0 ||
                        static_cast<uint64_t>(contentLength) > kMaxBodySize) {
                        // Negative / over-cap (including huge u64 values — the
                        // unsigned wrap of headerEnd+contentLength): hand the
                        // rejection to the connection layer as a 413 disconnect
                        if (bodyTooLarge) {
                            *bodyTooLarge = true;
                        }
                        return false;
                    }
                }
            }
        }

        if (!headersComplete) {
            return false; // incomplete
        }

        // Read the message body (subtraction form guards against wrap:
        // headerEnd ≤ data.size() always holds — every consumed line came
        // from data; the old headerEnd + contentLength form wrapped unsigned
        // into a small value → protocol confusion, audit C2)
        if (contentLength > 0) {
            const size_t headerEnd = bytesConsumed;
            if (data.size() - headerEnd < static_cast<size_t>(contentLength)) {
                return false; // incomplete
            }
            request.body = data.substr(headerEnd, static_cast<size_t>(contentLength));
            bytesConsumed += static_cast<size_t>(contentLength);
        }

        return true;
    }

private:
    static void parseQuery(const std::string& query, std::unordered_map<std::string, std::string>& params) {
        size_t start = 0;
        while (start < query.size()) {
            size_t pos = query.find('&', start);
            std::string pair = query.substr(start, pos - start);

            size_t eqPos = pair.find('=');
            if (eqPos != std::string::npos) {
                std::string key = pair.substr(0, eqPos);
                std::string value = pair.substr(eqPos + 1);
                params[key] = value;
            } else {
                params[pair] = "";
            }

            start = (pos == std::string::npos) ? std::string::npos : pos + 1;
        }
    }
};

//==============================================================================
// Request handler
//==============================================================================

using RequestHandler = std::function<Response(const Request&)>;

// Route matcher
class Router {
public:
    // Add a route
    void addRoute(const std::string& path, Method method, RequestHandler handler) {
        routes_.emplace_back(path, method, std::move(handler));
    }

    void get(const std::string& path, RequestHandler handler) {
        addRoute(path, Method::Get, std::move(handler));
    }

    void post(const std::string& path, RequestHandler handler) {
        addRoute(path, Method::Post, std::move(handler));
    }

    void put(const std::string& path, RequestHandler handler) {
        addRoute(path, Method::Put, std::move(handler));
    }

    void del(const std::string& path, RequestHandler handler) {
        addRoute(path, Method::Delete, std::move(handler));
    }

    // Route a request
    Response route(const Request& request) {
        for (const auto& route : routes_) {
            if (route.method == request.method && matchPath(route.path, request.uri)) {
                return route.handler(request);
            }
        }
        return Response::notFound();
    }

private:
    struct Route {
        std::string path;
        Method method;
        RequestHandler handler;

        Route(const std::string& p, Method m, RequestHandler h)
            : path(p), method(m), handler(std::move(h)) {}
    };

    std::vector<Route> routes_;

    static bool matchPath(const std::string& pattern, const std::string& path) {
        // Simple match with * wildcard support
        if (pattern == path) return true;
        if (pattern == "*") return true;
        if (pattern.back() == '*' && path.size() >= pattern.size() - 1) {
            return path.substr(0, pattern.size() - 1) == pattern.substr(0, pattern.size() - 1);
        }
        return false;
    }
};

//==============================================================================
// Built-in HTTP server / client (audit P1#7)
//==============================================================================

// Built-in HTTP server. Connection threads access state (router / connection
// table) via shared_ptr, so nothing dangles after the server is destroyed;
// stop() winds down: set the shutdown flag → connection threads exit on
// their periodic select → join all connection threads (the old detached
// threads captured a raw this and UAF'd after destruction, and connections_
// only ever grew — a leak).
class HttpServer {
public:
    virtual ~HttpServer() = default;
    virtual void setRouter(std::shared_ptr<Router> router) = 0;
    virtual Router* router() const = 0;
    virtual bool start(const std::string& address, uint16_t port) = 0;
    virtual void stop() = 0;
    virtual bool isRunning() const = 0;
    virtual size_t getConnectionCount() const = 0;
};

// Create the built-in HTTP server
std::unique_ptr<HttpServer> createHttpServer();

// Built-in HTTP client. receiveResponse carries a timeout and a response
// size cap (the old form blocked forever if the peer never sent, and could
// OOM); Content-Length / status-code parsing is wrapped in try (the old form
// threw on garbage values).
class HttpClient {
public:
    virtual ~HttpClient() = default;
    virtual bool connect(const std::string& host, uint16_t port, uint32_t timeoutMs = 5000) = 0;
    virtual void disconnect() = 0;
    virtual Response get(const std::string& uri, const Headers& headers = {}) = 0;
    virtual Response post(const std::string& uri, const std::string& body,
                          const std::string& contentType = "text/plain") = 0;
    virtual Response request(Method method, const std::string& uri,
                             const Headers& headers = {}, const std::string& body = "") = 0;
    virtual void setResponseTimeout(uint32_t timeoutMs) = 0;
    virtual void setMaxResponseSize(size_t maxSize) = 0;
};

// Create the built-in HTTP client
std::unique_ptr<HttpClient> createHttpClient();

// Convenience GET/POST (the old form ignored the url and always connected to
// localhost:80 — host/port/path are now parsed from the url)
Response httpGet(const std::string& url, uint32_t timeoutMs);
Response httpPost(const std::string& url, const std::string& body,
                  const std::string& contentType = "application/json",
                  uint32_t timeoutMs = 5000);

} // namespace http
} // namespace net
} // namespace apollo
