#pragma once

#include "apollo/network/messaging/protobuf_message.hpp"
#include "apollo/network/transport/socket.hpp"
#include <google/protobuf/service.h>
#include <google/protobuf/descriptor.h>
#include <unordered_map>
#include <memory>
#include <functional>
#include <future>
#include <queue>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>

namespace apollo::net {

/// RPC message type
enum class RpcMessageType {
    REQUEST = 1,
    RESPONSE = 2,
    ERR = 3
};

/// RPC request header
struct RpcRequestHeader {
    uint64_t id;              // request ID
    uint32_t serviceId;       // service ID
    uint32_t methodId;        // method ID

    // Serialize into the buffer
    bool Serialize(Buffer& buffer) const {
        buffer.Write(&id, sizeof(id));
        buffer.Write(&serviceId, sizeof(serviceId));
        buffer.Write(&methodId, sizeof(methodId));
        return true;
    }

    // Deserialize from the buffer
    bool Deserialize(Buffer& buffer) {
        if (buffer.GetReadableSize() < sizeof(id) + sizeof(serviceId) + sizeof(methodId)) {
            return false;
        }
        buffer.Read(&id, sizeof(id));
        buffer.Read(&serviceId, sizeof(serviceId));
        buffer.Read(&methodId, sizeof(methodId));
        return true;
    }
};

/// RPC response header
struct RpcResponseHeader {
    uint64_t id;              // request ID
    int32_t errorCode;        // error code (0 = success)

    // Serialize into the buffer
    bool Serialize(Buffer& buffer) const {
        buffer.Write(&id, sizeof(id));
        buffer.Write(&errorCode, sizeof(errorCode));
        return true;
    }

    // Deserialize from the buffer
    bool Deserialize(Buffer& buffer) {
        if (buffer.GetReadableSize() < sizeof(id) + sizeof(errorCode)) {
            return false;
        }
        buffer.Read(&id, sizeof(id));
        buffer.Read(&errorCode, sizeof(errorCode));
        return true;
    }
};

/// RPC controller
class RpcController : public google::protobuf::RpcController {
public:
    RpcController() : failed_(false), errorCode_(0) {}

    // RpcController implementation
    void Reset() override {
        failed_ = false;
        errorCode_ = 0;
        errorText_.clear();
    }

    bool Failed() const override {
        return failed_;
    }

    std::string ErrorText() const override {
        return errorText_;
    }

    void StartCancel() override {
        // TODO: implement cancellation
    }

    void SetFailed(const std::string& reason) override {
        failed_ = true;
        errorText_ = reason;
    }

    bool IsCanceled() const override {
        // TODO: implement cancellation
        return false;
    }

    void NotifyOnCancel([[maybe_unused]] google::protobuf::Closure* callback) override {
        // TODO: implement cancellation
    }

    // Extension methods
    void SetErrorCode(int32_t code) { errorCode_ = code; }
    int32_t GetErrorCode() const { return errorCode_; }

private:
    bool failed_;
    int32_t errorCode_;
    std::string errorText_;
};

/// RPC request message
template<typename Request>
class RpcRequestMessage : public ProtobufMessageWrapper<Request> {
public:
    using Ptr = std::shared_ptr<RpcRequestMessage<Request>>;

    RpcRequestMessage() : requestId_(0), serviceId_(0), methodId_(0) {}

    RpcRequestMessage(uint64_t requestId, uint32_t serviceId, uint32_t methodId,
                      const Request& request)
        : requestId_(requestId), serviceId_(serviceId), methodId_(methodId),
          ProtobufMessageWrapper<Request>(request) {}

    void SetRpcHeader(uint64_t requestId, uint32_t serviceId, uint32_t methodId) {
        requestId_ = requestId;
        serviceId_ = serviceId;
        methodId_ = methodId;
    }

    const RpcRequestHeader& GetRpcHeader() const {
        header_.id = requestId_;
        header_.serviceId = serviceId_;
        header_.methodId = methodId_;
        return header_;
    }

private:
    uint64_t requestId_;
    uint32_t serviceId_;
    uint32_t methodId_;
    mutable RpcRequestHeader header_;
};

/// RPC response message
template<typename Response>
class RpcResponseMessage : public ProtobufMessageWrapper<Response> {
public:
    using Ptr = std::shared_ptr<RpcResponseMessage<Response>>;

    RpcResponseMessage() : requestId_(0), errorCode_(0) {}

    RpcResponseMessage(uint64_t requestId, int32_t errorCode,
                       const Response& response)
        : requestId_(requestId), errorCode_(errorCode),
          ProtobufMessageWrapper<Response>(response) {}

    void SetRpcHeader(uint64_t requestId, int32_t errorCode) {
        requestId_ = requestId;
        errorCode_ = errorCode;
    }

    const RpcResponseHeader& GetRpcHeader() const {
        header_.id = requestId_;
        header_.errorCode = errorCode_;
        return header_;
    }

private:
    uint64_t requestId_;
    int32_t errorCode_;
    mutable RpcResponseHeader header_;
};

/// RPC client
class RpcClient {
public:
    explicit RpcClient(const std::string& serverAddr, int serverPort);
    ~RpcClient();

    /// Connect to the server
    bool Connect();

    /// Disconnect
    void Disconnect();

    /// Invoke an RPC method (synchronous)
    template<typename Request, typename Response>
    bool Call(uint32_t serviceId, uint32_t methodId,
              const Request& request, Response& response,
              int timeoutMs = 5000) {

        uint64_t requestId = GenerateRequestId();

        // Build the request
        auto reqMsg = std::make_shared<RpcRequestMessage<Request>>(
            requestId, serviceId, methodId, request);

        // promise/future used to wait for the response
        std::promise<RpcResponseMessage<Response>> promise;
        auto future = promise.get_future();

        // Register the callback
        {
            std::lock_guard<std::mutex> lock(callbackMutex_);
            callbacks_[requestId] = [&promise](RpcResponseMessage<Response>&& resp) {
                promise.set_value(std::move(resp));
            };
        }

        // Send the request
        if (!SendMessage(*reqMsg)) {
            RemoveCallback(requestId);
            return false;
        }

        // Wait for the response
        if (future.wait_for(std::chrono::milliseconds(timeoutMs)) == std::future_status::timeout) {
            RemoveCallback(requestId);
            return false;
        }

        auto respMsg = future.get();
        if (respMsg.GetRpcHeader().errorCode != 0) {
            return false;
        }

        response = *respMsg.GetTypedMessage();
        return true;
    }

    /// Invoke an RPC method (asynchronous)
    template<typename Request, typename Response>
    void AsyncCall(uint32_t serviceId, uint32_t methodId,
                   const Request& request,
                   std::function<void(const Response&, bool)> callback) {

        uint64_t requestId = GenerateRequestId();

        // Build the request
        auto reqMsg = std::make_shared<RpcRequestMessage<Request>>(
            requestId, serviceId, methodId, request);

        // Register the callback
        {
            std::lock_guard<std::mutex> lock(callbackMutex_);
            callbacks_[requestId] = [callback](RpcResponseMessage<Response>&& resp) {
                bool success = resp.GetRpcHeader().errorCode == 0;
                if (success) {
                    callback(*resp.GetTypedMessage(), true);
                } else {
                    Response emptyResponse;
                    callback(emptyResponse, false);
                }
            };
        }

        // Send the request
        SendMessage(*reqMsg);
    }

private:
    uint64_t GenerateRequestId() {
        return ++nextRequestId_;
    }

    bool SendMessage(const Message& msg);
    void RemoveCallback(uint64_t requestId);

    std::string serverAddr_;
    int serverPort_;
    std::unique_ptr<Socket> socket_;
    std::atomic<uint64_t> nextRequestId_{0};
    std::unordered_map<uint64_t, std::function<void(void)>> callbacks_;
    std::mutex callbackMutex_;
    std::thread receiveThread_;
    std::atomic<bool> running_{false};
};

/// RPC server
class RpcServer {
public:
    explicit RpcServer(int port);
    ~RpcServer();

    /// Register a service
    void RegisterService(std::shared_ptr<google::protobuf::Service> service);

    /// Start the server
    bool Start();

    /// Stop the server
    void Stop();

    /// Handle a single connection
    void HandleConnection(std::unique_ptr<Socket> client);

private:
    int port_;
    std::unique_ptr<Socket> serverSocket_;
    std::unordered_map<uint32_t, std::shared_ptr<google::protobuf::Service>> services_;
    std::unordered_map<uint32_t, std::string> serviceNames_;
    std::atomic<bool> running_{false};
    std::thread acceptThread_;
    std::vector<std::thread> handlerThreads_;

    void AcceptLoop();
};

/// RPC service manager
class RpcServiceManager {
public:
    static RpcServiceManager& Instance() {
        static RpcServiceManager instance;
        return instance;
    }

    /// Register a service with the manager
    void RegisterService(uint32_t serviceId,
                        std::shared_ptr<google::protobuf::Service> service);

    /// Look up a service
    std::shared_ptr<google::protobuf::Service> GetService(uint32_t serviceId);

    /// Get a service ID
    uint32_t GetServiceId(const std::string& serviceName) const;

    /// Get a method ID
    uint32_t GetMethodId(const std::string& serviceName,
                         const std::string& methodName) const;

private:
    struct PairHash {
        std::size_t operator()(const std::pair<std::string, std::string>& p) const {
            auto h1 = std::hash<std::string>{}(p.first);
            auto h2 = std::hash<std::string>{}(p.second);
            return h1 ^ (h2 << 1);
        }
    };

    std::unordered_map<uint32_t, std::shared_ptr<google::protobuf::Service>> services_;
    std::unordered_map<std::string, uint32_t> serviceIds_;
    std::unordered_map<std::pair<std::string, std::string>, uint32_t,
                       PairHash> methodIds_;
};

/// Service proxy factory (client side)
template<typename ServiceType>
class ServiceProxy {
public:
    ServiceProxy(RpcClient* client, uint32_t serviceId)
        : client_(client), serviceId_(serviceId) {}

    /// Get the service stub
    std::shared_ptr<typename ServiceType::Stub> GetStub() {
        return std::make_shared<typename ServiceType::Stub>(
            client_, serviceId_, this
        );
    }

private:
    RpcClient* client_;
    uint32_t serviceId_;
};

/// Service stub base class (server side)
class RpcServiceStub {
public:
    virtual ~RpcServiceStub() = default;
    virtual void CallMethod(const RpcRequestHeader& header,
                           const google::protobuf::Message& request,
                           RpcResponseHeader& responseHeader,
                           google::protobuf::Message& response) = 0;
};

/// Convenience macros
#define REGISTER_RPC_SERVICE(ServiceClass, ServiceId) \
    RpcServiceManager::Instance().RegisterService(ServiceId, \
        std::make_shared<ServiceClass>())

#define CREATE_RPC_CLIENT(ServerAddr, Port) \
    std::make_unique<RpcClient>(ServerAddr, Port)

#define CREATE_RPC_SERVER(Port) \
    std::make_unique<RpcServer>(Port)

}  // namespace apollo::net
