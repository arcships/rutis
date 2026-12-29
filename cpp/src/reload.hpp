#pragma once
#include <stdexcept>
#include <string>

namespace rutis::detail {
// Only transient contention is retryable. Rejected migrations and malformed
// artifacts must wait for another edit.
struct StateBusy : std::runtime_error {
    explicit StateBusy(const std::string& id)
        :std::runtime_error(id+": state busy, retry reload") {}
};
}
