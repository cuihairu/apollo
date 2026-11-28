/**
 * @file rpc.cpp
 * @brief RPC system implementation
 */

#include "apollo/net/rpc.h"
#include "apollo/net/session_manager.h"
#include "apollo/utils/time.h"
#include <cstring>

namespace apollo {
namespace net {

//==============================================================================
// RpcResponseWaiter implementation
//==============================================================================

RpcResponseWaiter::RpcResponseWaiter()
    : ready_(false), errorCode_(0) {
}

void RpcResponseWaiter::setResponse(const std::vector<uint8_t>& data, int32_t errorCode) {
    std::lock_guard<std::mutex> lock(mutex_);
    data_ = data;
    errorCode_ = errorCode;
    ready_ = true;
    cv_.notify_all();
}

bool RpcResponseWaiter::wait(std::vector<uint8_t>& data, int32_t& errorCode, int timeoutMs) {
    std::unique_lock<std::mutex> lock(mutex_);

    if (!cv_.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                     [this] { return ready_; })) {
        return false;  // timeout
    }

    data = data_;
    errorCode = errorCode_;
    return true;
}

void RpcResponseWaiter::cancel() {
    std::lock_guard<std::mutex> lock(mutex_);
    ready_ = true;
    errorCode_ = static_cast<int32_t>(RpcErrorCode::Timeout);
    cv_.notify_all();
}

//==============================================================================
// RpcServer implementation
//==============================================================================

RpcServer::RpcServer() {
}

void RpcServer::registerMethod(uint16_t serviceId, uint16_t methodId, RpcMethodHandler handler) {
    std::lock_guard<std::mutex> lock(mutex_);

    MethodKey key{serviceId, methodId};
    handlers_[key] = std::move(handler);
}

void RpcServer::unregisterMethod(uint16_t serviceId, uint16_t methodId) {
    std::lock_guard<std::mutex> lock(mutex_);

    MethodKey key{serviceId, methodId};
    handlers_.erase(key);
}

bool RpcServer::handleRequest(const RpcHeader& header, const uint8_t* data, size_t length,
                               std::vector<uint8_t>& responseData, int32_t& errorCode) {
    MethodKey key{header.serviceId, header.methodId};
    RpcMethodHandler handler;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = handlers_.find(key);
        if (it == handlers_.end()) {
            errorCode = static_cast<int32_t>(RpcErrorCode::NotFound);
            return false;
        }
        handler = it->second;
    }

    try {
        handler(data, length, responseData);
        errorCode = static_cast<int32_t>(RpcErrorCode::Success);
        return true;
    } catch (...) {
        errorCode = static_cast<int32_t>(RpcErrorCode::InternalError);
        return false;
    }
}

bool RpcServer::hasMethod(uint16_t serviceId, uint16_t methodId) const {
    std::lock_guard<std::mutex> lock(mutex_);

    MethodKey key{serviceId, methodId};
    return handlers_.find(key) != handlers_.end();
}

//==============================================================================
// RpcClient implementation
//==============================================================================

RpcClient::RpcClient()
    : nextRequestId_(1)
    , defaultTimeoutMs_(5000) {
}

RpcClient::~RpcClient() {
    // cancel all pending requests
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& pair : pendingRequests_) {
        pair.second->cancel();
    }
    pendingRequests_.clear();
}

bool RpcClient::call(ISession* session, uint16_t serviceId, uint16_t methodId,
                      const uint8_t* requestData, size_t requestLength,
                      std::vector<uint8_t>& responseData, int32_t& errorCode,
                      int timeoutMs) {
    if (!session) {
        errorCode = static_cast<int32_t>(RpcErrorCode::InvalidRequest);
        return false;
    }

    // generate the request ID
    uint32_t requestId = nextRequestId_++;

    // create the waiter
    auto waiter = std::make_unique<RpcResponseWaiter>();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pendingRequests_[requestId] = std::move(waiter);
    }

    // build the request header
    RpcHeader header;
    header.requestId = requestId;
    header.serviceId = serviceId;
    header.methodId = methodId;
    header.type = RpcMsgType::Request;
    header.errorCode = 0;

    // encode and send the request
    auto requestPacket = RpcHelper::encodeRequest(header, requestData, requestLength);
    if (!session->send(requestPacket)) {
        std::lock_guard<std::mutex> lock(mutex_);
        pendingRequests_.erase(requestId);
        errorCode = static_cast<int32_t>(RpcErrorCode::InternalError);
        return false;
    }

    // wait for the response
    RpcResponseWaiter* waiterPtr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        waiterPtr = pendingRequests_[requestId].get();
    }

    bool success = waiterPtr->wait(responseData, errorCode,
                                   timeoutMs > 0 ? timeoutMs : defaultTimeoutMs_);

    // clean up
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pendingRequests_.erase(requestId);
    }

    return success && errorCode == 0;
}

void RpcClient::asyncCall(ISession* session, uint16_t serviceId, uint16_t methodId,
                          const uint8_t* requestData, size_t requestLength,
                          AsyncCallback callback) {
    if (!session) {
        std::vector<uint8_t> emptyData;
        callback(emptyData, static_cast<int32_t>(RpcErrorCode::InvalidRequest));
        return;
    }

    uint32_t requestId = nextRequestId_++;

    // register the callback
    {
        std::lock_guard<std::mutex> lock(mutex_);
        asyncCallbacks_[requestId] = std::move(callback);
    }

    // build the request header
    RpcHeader header;
    header.requestId = requestId;
    header.serviceId = serviceId;
    header.methodId = methodId;
    header.type = RpcMsgType::Request;

    // send the request
    auto requestPacket = RpcHelper::encodeRequest(header, requestData, requestLength);
    session->send(requestPacket);
}

bool RpcClient::oneWayCall(ISession* session, uint16_t serviceId, uint16_t methodId,
                           const uint8_t* requestData, size_t requestLength) {
    if (!session) {
        return false;
    }

    RpcHeader header;
    header.requestId = 0;  // one-way calls need no request ID
    header.serviceId = serviceId;
    header.methodId = methodId;
    header.type = RpcMsgType::OneWay;

    auto packet = RpcHelper::encodeRequest(header, requestData, requestLength);
    return session->send(packet);
}

void RpcClient::handleResponse(const RpcHeader& header, const uint8_t* data, size_t length) {
    // look up the waiter of the synchronous request
    std::unique_ptr<RpcResponseWaiter> waiter;
    AsyncCallback asyncCallback;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        auto it = pendingRequests_.find(header.requestId);
        if (it != pendingRequests_.end()) {
            waiter = std::move(it->second);
            pendingRequests_.erase(it);
        }

        auto asyncIt = asyncCallbacks_.find(header.requestId);
        if (asyncIt != asyncCallbacks_.end()) {
            asyncCallback = std::move(asyncIt->second);
            asyncCallbacks_.erase(asyncIt);
        }
    }

    // set the response or invoke the callback
    std::vector<uint8_t> dataVec;
    if (data && length > 0) {
        dataVec.assign(data, data + length);
    }

    if (waiter) {
        waiter->setResponse(dataVec, header.errorCode);
    }

    if (asyncCallback) {
        asyncCallback(dataVec, header.errorCode);
    }
}

void RpcClient::cleanupTimeouts() {
    std::lock_guard<std::mutex> lock(mutex_);

    // Simplified handling: a real implementation should track the time of
    // each request; not implemented here for now
}

//==============================================================================
// RpcManager implementation
//==============================================================================

RpcManager& RpcManager::instance() {
    static RpcManager instance;
    return instance;
}

void RpcManager::initialize() {
    // initialize the RPC system
}

void RpcManager::handleMessage(const uint8_t* data, size_t length, ISession* session) {
    if (!data || length < RpcHeader::SIZE) {
        return;
    }

    // parse the message header
    RpcHeader header;
    if (!RpcHelper::parseHeader(data, length, header)) {
        return;
    }

    const uint8_t* bodyData = data + RpcHeader::SIZE;
    size_t bodyLength = length - RpcHeader::SIZE;

    switch (header.type) {
        case RpcMsgType::Request:
        case RpcMsgType::OneWay: {
            // handle the server-side request
            std::vector<uint8_t> responseData;
            int32_t errorCode = 0;

            server_.handleRequest(header, bodyData, bodyLength, responseData, errorCode);

            // send the response (except for one-way calls)
            if (header.type == RpcMsgType::Request && session) {
                header.type = RpcMsgType::Response;
                header.errorCode = errorCode;

                auto responsePacket = RpcHelper::encodeResponse(header,
                    responseData.data(), responseData.size());
                session->send(responsePacket);
            }
            break;
        }

        case RpcMsgType::Response:
        case RpcMsgType::Error: {
            // handle the client-side response
            client_.handleResponse(header, bodyData, bodyLength);
            break;
        }

        default:
            break;
    }
}

//==============================================================================
// RpcHelper implementation
//==============================================================================

namespace RpcHelper {

std::vector<uint8_t> encodeRequest(const RpcHeader& header, const uint8_t* data, size_t length) {
    std::vector<uint8_t> result(RpcHeader::SIZE + length);

    // encode the message header
    header.encode(result.data());

    // copy the data
    if (data && length > 0) {
        std::memcpy(result.data() + RpcHeader::SIZE, data, length);
    }

    return result;
}

std::vector<uint8_t> encodeResponse(const RpcHeader& header, const uint8_t* data, size_t length) {
    std::vector<uint8_t> result(RpcHeader::SIZE + length);

    // encode the message header
    header.encode(result.data());

    // copy the data
    if (data && length > 0) {
        std::memcpy(result.data() + RpcHeader::SIZE, data, length);
    }

    return result;
}

bool parseHeader(const uint8_t* data, size_t length, RpcHeader& header) {
    if (!data || length < RpcHeader::SIZE) {
        return false;
    }

    return header.decode(data);
}

} // namespace RpcHelper

} // namespace net
} // namespace apollo
