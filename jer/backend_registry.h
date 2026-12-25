#pragma once
// JER backend plugin registry: version-checked registration, platform
// selection, optional dynamic loading, and backend self-tests.
#include "jer/backend_api.h"
#include "jer/platform.h"

#include <string>
#include <vector>

namespace jms {

// Registers a backend after verifying magic, ABI version, IR protocol version
// and the required vtable slots. Throws JmsError on any mismatch.
void backend_register(const JmsBackendVTable* vt, bool front = false);

// Selects the backend matching the platform fingerprint. Returns nullptr when
// no backend for that platform is linked/loaded (caller keeps TRACK_UNRESOLVED
// or reports an explicit error).
const JmsBackendVTable* backend_for_platform(const PlatformDesc& p);

// All registered backends, in registration order.
std::vector<const JmsBackendInfo*> registered_backends();

// Loads a backend from a shared library exporting jms_backend_entry().
// Returns nullptr if the ABI/protocol handshake fails; throws JmsError if the
// library cannot be opened or has no entry point. `front` puts the plugin ahead
// of statically registered backends (used by explicit JMS_BACKEND_PLUGIN).
const JmsBackendVTable* backend_load(const std::string& path,
                                     bool front = false);

// Runs every registered backend's byte-level encoder conformance check.
bool backend_selftest_all();

} // namespace jms
