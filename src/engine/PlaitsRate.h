#pragma once
#include <cstdio>

#include "engine/PlaitsVoice.h"
#include "plaits/resources.h"

#define TWILL_JOIN_TOKENS(a, b) a##b
#define TWILL_JOIN(a, b) TWILL_JOIN_TOKENS(a, b)

namespace TWILL_JOIN(plaits_, PLAITS_SAMPLE_RATE) {
using namespace ::plaits;
}

#define plaits TWILL_JOIN(plaits_, PLAITS_SAMPLE_RATE)
