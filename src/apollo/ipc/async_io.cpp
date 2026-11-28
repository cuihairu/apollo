/**
 * @file async_io.cpp
 * @brief Cross-platform async I/O implementation (IOCP / io_uring / epoll / kqueue)
 */

#include "apollo/ipc/async_io.h"
#include <algorithm>
#include <iostream>

#ifdef _WIN32
    #pragma comment(lib, "ws2_32.lib")
#endif

namespace apollo {
namespace ipc {

//==============================================================================
// Platform detection and backend names
//==============================================================================

const char* IoMultiplexer::getBackendName() {
#if defined(APOLLO_IO_IOCP)
    return "IOCP (Windows I/O Completion Ports)";
#elif defined(APOLLO_IO_URING)
    return "io_uring (Linux async I/O)";
#elif defined(APOLLO_IO_EPOLL)
    return "epoll (Linux compatible)";
#elif defined(APOLLO_IO_KQUEUE)
    return "kqueue (BSD/macOS)";
#else
    return "Unknown";
#endif
}

//==============================================================================
// Factory methods
//==============================================================================

std::unique_ptr<IoMultiplexer> IoMultiplexer::create(size_t maxEvents) {
#if defined(APOLLO_IO_IOCP)
    return std::make_unique<IocpMultiplexer>(maxEvents);
#elif defined(APOLLO_IO_URING)
    return std::make_unique<IoUringMultiplexer>(maxEvents, maxEvents / 4);
#elif defined(APOLLO_IO_EPOLL)
    return std::make_unique<EpollMultiplexer>(maxEvents);
#elif defined(APOLLO_IO_KQUEUE)
    return std::make_unique<KqueueMultiplexer>(maxEvents);
#else
    #error "No supported IO backend for this platform"
#endif
}

} // namespace ipc
} // namespace apollo

