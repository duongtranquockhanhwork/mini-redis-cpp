#pragma once

#include <cstddef>

#include "core/keyspace.hpp"

namespace mr {

// Roughly how many bytes a key and its value take up. For a large collection
// that is worked out from a sample of its elements.
std::size_t memoryUsage(const Keyspace::Entry& entry);

}  // namespace mr
