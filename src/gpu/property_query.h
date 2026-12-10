#pragma once

#include "fvm_format.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace gpu {

// CPU-side property lookup, keyed by instance index.
//
// The property table is flat and lives in the mapped file, so a lookup is a
// pair of pointer dereferences - no hash map is built for 310k instances.
class PropertyQuery
{
public:
    explicit PropertyQuery(const fvm::Model& model);

    bool has(uint32_t instanceId) const;
    std::string_view name(uint32_t instanceId) const;
    bool getValue(uint32_t instanceId, std::string_view key, std::string_view* out) const;
    size_t valueCount(uint32_t instanceId) const;
    fvm::PropertyStore::Value value(uint32_t instanceId, size_t index) const;

private:
    const fvm::Model& _model;
};
} // namespace gpu

