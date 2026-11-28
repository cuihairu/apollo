#pragma once

#include <string>
#include <functional>
#include <memory>
#include <vector>
#include <cstdint>

namespace apollo {
namespace net {
namespace websocket {

//==============================================================================
// WebSocket status codes
//==============================================================================

enum class OpCode : uint8_t {
    Continuation = 0x0,   // continuation frame
    Text = 0x1,           // text frame
    Binary = 0x2,         // binary frame
    Close = 0x8,          // close the connection
    Ping = 0x9,           // Ping
    Pong = 0xA            // Pong
};

//==============================================================================
// WebSocket close statuses
//==============================================================================

enum class CloseStatus : uint16_t {
    Normal = 1000,                    // normal closure
    GoingAway = 1001,                 // endpoint going away
    ProtocolError = 1002,             // protocol error
    UnsupportedData = 1003,           // unsupported data type
    NoStatus = 1005,                  // no status code (reserved)
    AbnormalClose = 1006,             // abnormal closure (reserved)
    InvalidFramePayload = 1007,       // invalid frame payload
    PolicyViolation = 1008,           // policy violation
    MessageTooBig = 1009,             // message too big
    MandatoryExtension = 1010,        // extension required
    InternalError = 1011,             // internal error
    TLSHandshakeFailed = 1015         // TLS handshake failed
};

//==============================================================================
// WebSocket message
//==============================================================================

struct Message {
    OpCode opcode;           // opcode
    std::vector<uint8_t> data;  // payload
    bool isFinal;            // whether this is the final frame

    Message() : opcode(OpCode::Text), isFinal(true) {}

    Message(OpCode op, std::vector<uint8_t> d, bool final = true)
        : opcode(op), data(std::move(d)), isFinal(final) {}

    // Convenience queries
    bool isText() const { return opcode == OpCode::Text; }
    bool isBinary() const { return opcode == OpCode::Binary; }
    bool isControl() const {
        return opcode == OpCode::Close || opcode == OpCode::Ping || opcode == OpCode::Pong;
    }

    // Get the text content
    std::string getText() const {
        if (isText() && !data.empty()) {
            return std::string(data.begin(), data.end());
        }
        return "";
    }

    // Create a text message
    static Message text(const std::string& text) {
        std::vector<uint8_t> data(text.begin(), text.end());
        return Message(OpCode::Text, std::move(data));
    }

    // Create a binary message
    static Message binary(const std::vector<uint8_t>& data) {
        return Message(OpCode::Binary, data);
    }

    // Create a binary message (from pointer + size)
    static Message binary(const uint8_t* data, size_t size) {
        return Message(OpCode::Binary, std::vector<uint8_t>(data, data + size));
    }

    // Create a close message
    static Message close(CloseStatus status = CloseStatus::Normal) {
        uint16_t code = static_cast<uint16_t>(status);
        std::vector<uint8_t> data;
        data.push_back((code >> 8) & 0xFF);
        data.push_back(code & 0xFF);
        return Message(OpCode::Close, std::move(data));
    }

    // Create a Ping message
    static Message ping() {
        return Message(OpCode::Ping, {});
    }

    // Create a Pong message
    static Message pong() {
        return Message(OpCode::Pong, {});
    }
};

//==============================================================================
// WebSocket configuration
//==============================================================================

struct Config {
    uint32_t maxMessageSize = 16 * 1024 * 1024;  // max message size (16MB)
    uint32_t maxFrameSize = 64 * 1024;           // max frame size (64KB)
    uint32_t handshakeTimeoutMs = 5000;          // handshake timeout
    bool enableCompression = false;              // enable compression
    bool autoPing = false;                       // automatic ping
    uint32_t pingIntervalMs = 30000;             // ping interval (30s)
    uint32_t pongTimeoutMs = 10000;              // pong timeout
};

//==============================================================================
// WebSocket event callbacks
//==============================================================================

struct Callbacks {
    std::function<void()> onOpen;                           // connection established
    std::function<void(const Message&)> onMessage;          // message received
    std::function<void(CloseStatus, const std::string&)> onClose;  // connection closed
    std::function<void(const std::string&)> onError;        // error occurred

    Callbacks() = default;
};

//==============================================================================
// WebSocket handshake
//==============================================================================

class Handshake {
public:
    // Generate the server handshake response
    static std::string generateServerResponse(
        const std::string& acceptKey,
        const std::string& protocol = "");

    // Generate the client handshake request
    static std::string generateClientRequest(
        const std::string& uri,
        const std::string& host,
        const std::string& origin = "",
        const std::vector<std::string>& protocols = {});

    // Validate Sec-WebSocket-Accept
    static bool validateAccept(
        const std::string& acceptKey,
        const std::string& expectedKey);

    // Compute Sec-WebSocket-Accept
    static std::string computeAcceptKey(const std::string& clientKey);

    // Parse the handshake request
    static bool parseClientRequest(
        const std::string& request,
        std::string& uri,
        std::string& host,
        std::string& clientKey,
        std::string& protocol,
        std::string& version);

    // Extract the WebSocket key from raw data
    static std::string extractWebSocketKey(const std::string& handshakeData);
};

//==============================================================================
// WebSocket frame parser
//==============================================================================

class FrameParser {
public:
    struct Frame {
        bool final;              // whether this is the final frame
        bool masked;             // whether masked
        OpCode opcode;           // opcode
        std::vector<uint8_t> payload;  // payload data
    };

    FrameParser();
    ~FrameParser();

    // Parse a frame
    // Returns: >0 on success, the frame size
    //           0 when more data is needed
    //          -1 on a parse error
    int parse(const uint8_t* data, size_t size, Frame& frame);

    // Encode a frame
    static std::vector<uint8_t> encode(
        OpCode opcode,
        const uint8_t* payload,
        size_t payloadSize,
        bool mask = true,         // client sends masked, server does not
        bool final = true);

    // Encode a text frame
    static std::vector<uint8_t> encodeText(const std::string& text, bool mask = false);

    // Encode a binary frame
    static std::vector<uint8_t> encodeBinary(const std::vector<uint8_t>& data, bool mask = false);

    // Encode a close frame
    static std::vector<uint8_t> encodeClose(CloseStatus status, const std::string& reason = "");

    // Encode a Ping frame
    static std::vector<uint8_t> encodePing(const std::vector<uint8_t>& data = {});

    // Encode a Pong frame
    static std::vector<uint8_t> encodePong(const std::vector<uint8_t>& data = {});

private:
    class Impl;
    Impl* impl_;
};

//==============================================================================
// WebSocket server connection
//==============================================================================

class ServerConnection {
public:
    virtual ~ServerConnection() = default;

    // Send a message
    virtual bool send(const Message& message) = 0;

    // Send text
    virtual bool sendText(const std::string& text) = 0;

    // Send binary data
    virtual bool sendBinary(const std::vector<uint8_t>& data) = 0;

    // Send a close
    virtual bool sendClose(CloseStatus status = CloseStatus::Normal,
                          const std::string& reason = "") = 0;

    // Send a ping
    virtual bool sendPing(const std::vector<uint8_t>& data = {}) = 0;

    // Get the remote address
    virtual std::string getRemoteAddress() const = 0;

    // Get the connection ID
    virtual uint64_t getConnectionId() const = 0;

    // Whether connected
    virtual bool isConnected() const = 0;

    // Close the connection
    virtual void close() = 0;
};

//==============================================================================
// WebSocket client connection
//==============================================================================

class ClientConnection {
public:
    virtual ~ClientConnection() = default;

    // Connect to the server
    virtual bool connect(const std::string& url,
                        const Callbacks& callbacks,
                        const Config& config = {}) = 0;

    // Disconnect
    virtual void disconnect() = 0;

    // Send a message
    virtual bool send(const Message& message) = 0;

    // Send text
    virtual bool sendText(const std::string& text) = 0;

    // Send binary data
    virtual bool sendBinary(const std::vector<uint8_t>& data) = 0;

    // Close the connection
    virtual bool close(CloseStatus status = CloseStatus::Normal,
                      const std::string& reason = "") = 0;

    // Get the connection state
    virtual bool isConnected() const = 0;

    // Get the connection URL
    virtual std::string getUrl() const = 0;

    // Update (process received data)
    virtual void update() = 0;
};

//==============================================================================
// WebSocket server
//==============================================================================

class Server {
public:
    virtual ~Server() = default;

    // Start the server
    virtual bool start(const std::string& host, uint16_t port,
                      const Callbacks& callbacks,
                      const Config& config = {}) = 0;

    // Stop the server
    virtual void stop() = 0;

    // Whether currently running
    virtual bool isRunning() const = 0;

    // Broadcast a message to all connections
    virtual void broadcast(const Message& message) = 0;

    // Broadcast text to all connections
    virtual void broadcastText(const std::string& text) = 0;

    // Get the connection count
    virtual size_t getConnectionCount() const = 0;

    // Get a connection (shared_ptr: the caller keeps a safe handle after the
    // connection table erases it; the original raw pointer dangles after a
    // concurrent close — audit P1#6)
    virtual std::shared_ptr<ServerConnection> getConnection(uint64_t connId) const = 0;

    // Set up routing (path-based)
    using RouteHandler = std::function<bool(ServerConnection*, const std::string& path)>;
    virtual void setRoute(const std::string& path, RouteHandler handler) = 0;
};

//==============================================================================
// Factory functions
//==============================================================================

// Create a WebSocket server
std::unique_ptr<Server> createServer();

// Create a WebSocket client
std::unique_ptr<ClientConnection> createClient();

//==============================================================================
// Convenience functions
//==============================================================================

// Parse a WebSocket URL
struct UrlInfo {
    bool ssl;
    std::string host;
    uint16_t port;
    std::string path;
    std::string query;
};

UrlInfo parseUrl(const std::string& url);

// Generate Sec-WebSocket-Key
std::string generateWebSocketKey();

// Base64 encode
std::string base64Encode(const std::vector<uint8_t>& data);

// Base64 decode
std::vector<uint8_t> base64Decode(const std::string& data);

// SHA-1 hash
std::vector<uint8_t> sha1(const std::string& data);

} // namespace websocket
} // namespace net
} // namespace apollo
