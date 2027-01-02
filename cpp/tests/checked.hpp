#pragma once
#include <iostream>

// Emit a receipt only after the named assertions have returned. A skipped
// body or an early return from main cannot satisfy the acceptance runner.
#define RUTIS_CHECKED(test, ...) do { test(__VA_ARGS__); std::cout << "PASS " #test << std::endl; } while (false)
