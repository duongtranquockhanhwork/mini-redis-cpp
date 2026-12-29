#pragma once

#include "core/keyspace.hpp"

namespace mr {

// Writes the dataset to fd as a list of commands that rebuild it.
bool writeSnapshot(const Keyspace& db, int fd);

// write(2) until everything is out or an error occurs (see errno).
bool writeAll(int fd, const char* data, std::size_t size);

}  // namespace mr
