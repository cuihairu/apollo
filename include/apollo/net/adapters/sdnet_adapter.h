#pragma once

#include "apollo/net/net.h"
#include <atomic>
#include <cstdio>

// Define the SDNet backend selection
#define APOLLO_USE_SDNET
#ifdef APOLLO_USE_SDNET

// Split units (LAY-007): SSCP facade types / utilities / connection and frame
// parsing / session mapping / listener and connector / network manager — the
// original single header was split by responsibility; this aggregation keeps
// the include surface unchanged
#include "apollo/net/adapters/sdnet_sscp.h"
#include "apollo/net/adapters/sdnet_util.h"
#include "apollo/net/adapters/sdnet_connection.h"
#include "apollo/net/adapters/sdnet_session.h"
#include "apollo/net/adapters/sdnet_endpoint.h"
#include "apollo/net/adapters/sdnet_manager.h"

#endif // APOLLO_USE_SDNET
