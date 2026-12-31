#pragma once

#include <cstdint>
#include <memory>

namespace horizon::lod {
struct TesseraVisuals;
}

namespace horizon::mc::v26_60_9::tessera_bridge {

// Tessera API 4 is optional: absent DLL = 0 / empty snapshot.
std::uint64_t revision();
std::shared_ptr<lod::TesseraVisuals const> snapshot(std::uint64_t revision);
bool                                         refreshAvailability();
void                                         reset();
bool                                         suppress(bool suppressed);

} // namespace horizon::mc::v26_60_9::tessera_bridge
