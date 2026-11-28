#include "apollo/network/rpc/rpc.hpp"
#include <chrono>

namespace apollo::net {

// RpcClient implementation
RpcClient::RpcClient(const std::string& serverAddr, int serverPort)
    : serverAddr_(serverAddr), serverPort_(serverPort) {
}

RpcClient::~RpcClient() {
    Disconnect();
}

bool RpcClient::Connect() {
    socket_ = std::make_unique<Socket>();

    if (!socket_->CreateTCP()) {
        return false;
    }

    NetAddress addr(serverAddr_, static_cast<uint16_t>(serverPort_));
    if (!socket_->Connect(addr)) {
        return false;
    }

    running_ = true;
    receiveThread_ = std::thread([this]() {
        while (running_) {
            // receive response messages
            Buffer buffer;
            // TODO: implement complete message receive logic
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    });

    return true;
}

void RpcClient::Disconnect() {
    running_ = false;
    if (socket_) {
        socket_->Close();
    }
    if (receiveThread_.joinable()) {
        receiveThread_.join();
    }
    socket_.reset();
}

bool RpcClient::SendMessage(const Message& msg) {
    if (!socket_ || !socket_->IsConnected()) {
        return false;
    }

    Buffer buffer;
    if (!msg.Serialize(buffer)) {
        return false;
    }

    if (buffer.Size() == 0) {
        return true;
    }
    return socket_->SendAll(buffer.Data(), buffer.Size());
}

void RpcClient::RemoveCallback(uint64_t requestId) {
    std::lock_guard<std::mutex> lock(callbackMutex_);
    callbacks_.erase(requestId);
}

// RpcServer implementation
RpcServer::RpcServer(int port) : port_(port) {
}

RpcServer::~RpcServer() {
    Stop();
}

void RpcServer::RegisterService(std::shared_ptr<google::protobuf::Service> service) {
    if (!service) {
        return;
    }

    std::string serviceName = std::string(service->GetDescriptor()->full_name());
    uint32_t serviceId = RpcServiceManager::Instance().GetServiceId(serviceName);
    if (serviceId == 0) {
        serviceId = static_cast<uint32_t>(std::hash<std::string>{}(serviceName) & 0xFFFFFFFFu);
        if (serviceId == 0) {
            serviceId = 1;
        }
        RpcServiceManager::Instance().RegisterService(serviceId, service);
    }
    services_[serviceId] = service;
    serviceNames_[serviceId] = serviceName;
}

bool RpcServer::Start() {
    serverSocket_ = std::make_unique<Socket>();

    if (!serverSocket_->CreateTCP()) {
        return false;
    }

    if (!serverSocket_->Bind(NetAddress("0.0.0.0", static_cast<uint16_t>(port_)))) {
        return false;
    }

    if (!serverSocket_->Listen(128)) {
        return false;
    }

    running_ = true;
    acceptThread_ = std::thread([this]() {
        AcceptLoop();
    });

    return true;
}

void RpcServer::Stop() {
    running_ = false;
    if (serverSocket_) {
        serverSocket_->Close();
    }
    if (acceptThread_.joinable()) {
        acceptThread_.join();
    }
    for (auto& thread : handlerThreads_) {
        if (thread.joinable()) {
            thread.join();
        }
    }
}

void RpcServer::AcceptLoop() {
    while (running_) {
        auto client = serverSocket_->Accept();
        if (client) {
            // create a handler thread for each connection
            handlerThreads_.emplace_back([this, client = std::move(client)]() mutable {
                HandleConnection(std::move(client));
            });
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
}

void RpcServer::HandleConnection(std::unique_ptr<Socket> client) {
    if (!client) {
        return;
    }

    while (running_) {
        // receive requests
        Buffer buffer;
        // TODO: implement complete request receive and handling logic

        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

// RpcServiceManager implementation
void RpcServiceManager::RegisterService(uint32_t serviceId,
                                       std::shared_ptr<google::protobuf::Service> service) {
    if (!service) {
        return;
    }

    services_[serviceId] = service;
    const auto* descriptor = service->GetDescriptor();
    std::string serviceName = std::string(descriptor->full_name());
    serviceIds_[serviceName] = serviceId;

    // register method IDs
    for (int i = 0; i < descriptor->method_count(); ++i) {
        const auto* method = descriptor->method(i);
        methodIds_[{serviceName, std::string(method->name())}] = static_cast<uint32_t>(i);
    }
}

std::shared_ptr<google::protobuf::Service> RpcServiceManager::GetService(uint32_t serviceId) {
    auto it = services_.find(serviceId);
    return (it != services_.end()) ? it->second : nullptr;
}

uint32_t RpcServiceManager::GetServiceId(const std::string& serviceName) const {
    auto it = serviceIds_.find(serviceName);
    return (it != serviceIds_.end()) ? it->second : 0;
}

uint32_t RpcServiceManager::GetMethodId(const std::string& serviceName,
                                        const std::string& methodName) const {
    auto it = methodIds_.find({serviceName, methodName});
    return (it != methodIds_.end()) ? it->second : 0;
}

}  // namespace apollo::net
