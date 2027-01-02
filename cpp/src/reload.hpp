#pragma once
#include <stdexcept>
#include <string>

namespace rutis::detail {
// Only failure to start a default language runtime is row-local. An invalid
// schema, rejected policy or broken plugin must keep its own diagnostic.
struct StartupFailed : std::runtime_error { using std::runtime_error::runtime_error; };
// Initial admission can reject one isolated row while bringing up its
// neighbours. A replacement must still roll back the whole candidate.
struct RowRefused : std::runtime_error { using std::runtime_error::runtime_error; };
// Only transient contention is retryable. Rejected migrations and malformed
// artifacts must wait for another edit.
struct StateBusy : std::runtime_error {
    explicit StateBusy(const std::string& id)
        :std::runtime_error(id+": state busy, retry reload") {}
};
}
