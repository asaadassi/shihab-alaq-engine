#pragma once

namespace SymbolPrefetch {

// Starts a background pass that fills missing online symbol-cache entries for
// enabled mods. The service calls this before Explorer is injected, so a later
// Explorer start can resolve symbols from the local cache.
void Start();
void Stop();

}  // namespace SymbolPrefetch
