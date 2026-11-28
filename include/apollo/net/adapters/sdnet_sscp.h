#pragma once

// SSEngine namespace and type definitions
// NOTE: the SSEngine headers and the correct include paths must be configured
//       for actual use
namespace SSCP {

// Basic type definitions (compatible with SSEngine)
using INT8 = signed char;
using UINT8 = unsigned char;
using INT16 = signed short;
using UINT16 = unsigned short;
using INT32 = signed int;
using UINT32 = unsigned int;
using INT64 = long long;
using UINT64 = unsigned long long;

// Version structure
struct SSSVersion {
    UINT16 wMajorVersion;
    UINT16 wMinorVersion;
    UINT16 wCompatibleVersion;
    UINT16 wBuildNumber;
};

// Base interface
class ISSBase {
public:
    virtual ~ISSBase() {}
    virtual void AddRef() = 0;
    virtual UINT32 QueryRef() = 0;
    virtual void Release() = 0;
    virtual SSSVersion GetVersion() = 0;
    virtual const char* GetModuleName() = 0;
};

// Forward declarations
class ISSConnection;
class ISSPacketParser;
class ISSSessionFactory;

// Network error codes
enum ESDNetErrCode {
    NET_BIND_FAIL = -7,
    NET_CONNECT_FAIL = -6,
    NET_SYSTEM_ERROR = -5,
    NET_RECV_ERROR = -4,
    NET_SEND_ERROR = -3,
    NET_SEND_OVERFLOW = -2,
    NET_PACKET_ERROR = -1,
    NET_SUCCESS = 0
};

// I/O types
constexpr UINT32 NETIO_COMPLETIONPORT = 1;
constexpr UINT32 NETIO_COMPLETIONPORT_GATE = 11;
constexpr UINT32 NETIO_ASYNCSELECT = 2;
constexpr UINT32 NETIO_EPOLL = 10;
constexpr UINT32 NETIO_EPOLL_GATE = 101;

/**
 * @brief SSEngine connection interface
 */
class ISSConnection {
public:
    virtual ~ISSConnection() {}
    virtual bool IsConnected() = 0;
    virtual void Send(const char* pBuf, UINT32 dwLen) = 0;
    virtual void DelaySend(const char* pBuf, UINT32 dwLen) = 0;
    virtual void SetOpt(UINT32 dwType, void* pOpt) = 0;
    virtual void Disconnect() = 0;
    virtual const UINT32 GetRemoteIP() = 0;
    virtual const char* GetRemoteIPStr() = 0;
    virtual UINT16 GetRemotePort() = 0;
    virtual const UINT32 GetLocalIP() = 0;
    virtual const char* GetLocalIPStr() = 0;
    virtual UINT16 GetLocalPort() = 0;
    virtual UINT32 GetSendBufFree() = 0;
};

/**
 * @brief SSEngine session interface
 */
class ISSSession {
public:
    virtual ~ISSSession() {}
    virtual void SetConnection(ISSConnection* poConnection) = 0;
    virtual void OnEstablish() = 0;
    virtual void OnTerminate() = 0;
    virtual bool OnError(INT32 nModuleErr, INT32 nSysErr) = 0;
    virtual void OnRecv(const char* pBuf, UINT32 dwLen) = 0;
    virtual void Release() = 0;
    virtual void ActiveClose() {}
    virtual bool IsActiveClose() { return false; }
    virtual void SetActiveClose(bool bFlag) {}
};

/**
 * @brief SSEngine packet parser interface
 */
class ISSPacketParser {
public:
    virtual ~ISSPacketParser() {}
    virtual INT32 ParsePacket(const char* pBuf, UINT32 dwLen) = 0;
    virtual INT32 ParseFirstPacket(const char* pBuf, UINT32 dwLen) {
        return ParsePacket(pBuf, dwLen);
    }
};

/**
 * @brief SSEngine session factory interface
 */
class ISSSessionFactory {
public:
    virtual ~ISSSessionFactory() {}
    virtual ISSSession* CreateSession(ISSConnection* poConnection) = 0;
};

/**
 * @brief SSEngine listener interface
 */
class ISSListener {
public:
    virtual ~ISSListener() {}
    virtual void SetPacketParser(ISSPacketParser* poPacketParser) = 0;
    virtual void SetSessionFactory(ISSSessionFactory* poSessionFactory) = 0;
    virtual void SetBufferSize(UINT32 dwRecvBufSize, UINT32 dwSendBufSize) = 0;
    virtual void SetOpt(UINT32 dwType, void* pOpt) = 0;
    virtual bool Start(const char* pszIP, UINT16 wPort, bool bReUseAddr = true) = 0;
    virtual bool Stop() = 0;
    virtual void Release() = 0;
};

/**
 * @brief SSEngine connector interface
 */
class ISSConnector {
public:
    virtual ~ISSConnector() {}
    virtual void SetPacketParser(ISSPacketParser* poPakcetParser) = 0;
    virtual void SetSession(ISSSession* poSession) = 0;
    virtual ISSSession* GetSession() = 0;
    virtual void SetBufferSize(UINT32 dwRecvBufSize, UINT32 dwSendBufSize) = 0;
    virtual int Connect(const char* pszIP, UINT16 wPort) = 0;
    virtual int ReConnect() = 0;
    virtual void Release() = 0;
    virtual void SetOpt(UINT32 dwType, void* pOpt) = 0;
};

/**
 * @brief SSEngine network module interface
 */
class ISSNet : public ISSBase {
public:
    virtual ~ISSNet() {}
    virtual ISSConnector* CreateConnector(UINT32 dwNetIOType) = 0;
    virtual ISSListener* CreateListener(UINT32 dwNetIOType) = 0;
    virtual bool Run(INT32 nCount = -1) = 0;
};

// SDNet module access function (must be provided at link time)
// ISSNet* SSNetGetModule(const SSSVersion* pstVersion);

} // namespace SSCP

