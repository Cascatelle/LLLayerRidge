#include "ll/api/mod/RegisterHelper.h"

namespace horizon::mc::v26_60_9 {
namespace {

class HorizonMod {
public:
    static HorizonMod& instance() {
        static HorizonMod mod;
        return mod;
    }

    bool load() noexcept { return true; }
    bool enable() noexcept { return true; }
    bool disable() noexcept { return true; }
    bool unload() noexcept { return true; }
};

} // namespace
} // namespace horizon::mc::v26_60_9

using horizon::mc::v26_60_9::HorizonMod;

LL_REGISTER_MOD(HorizonMod, HorizonMod::instance())
