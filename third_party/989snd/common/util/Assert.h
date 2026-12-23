// PocketKiln's stand-in for jak-project's Assert.h: bad data is an exception the caller catches
#pragma once
#include <stdexcept>
#define ASSERT(x) do { if (!(x)) throw std::runtime_error("989snd: " #x); } while (0)
#define ASSERT_MSG(x, m) ASSERT(x)
#define ASSERT_NOT_REACHED() throw std::runtime_error("989snd: not reached")
