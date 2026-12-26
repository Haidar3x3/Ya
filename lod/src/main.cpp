#include "bedrock_lod/mod.hpp"

#if defined(__ANDROID__) && defined(BEDROCK_LOD_USE_PRELOADER)
#include <pl/Mod.hpp>

PL_REGISTER_MOD(bedrock_lod::BedrockLodMod, bedrock_lod::BedrockLodMod::instance());
#endif
