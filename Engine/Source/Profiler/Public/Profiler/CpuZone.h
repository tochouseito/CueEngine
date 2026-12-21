#pragma once

// 呼出位置と寿命を変えず、無効な構成では引数の評価も行わない
#if defined(CUE_PROFILE_ZONES)
#include <tracy/Tracy.hpp>
#define CUE_PROFILE_ZONE(a_variable, a_name) ZoneNamedN(a_variable, a_name, true)
#else
#define CUE_PROFILE_ZONE(a_variable, a_name) static_cast<void>(0)
#endif
