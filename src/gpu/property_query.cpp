#include "property_query.h"

namespace gpu {

// ---------------------------------------------------------------------------
// PropertyQuery
// ---------------------------------------------------------------------------

PropertyQuery::PropertyQuery(const fvm::Model& model) : _model(model) {}

bool PropertyQuery::has(uint32_t instanceId) const
{
    const fvm::Instance* instances = _model.instanceData();
    if (!instances || instanceId >= _model.instanceCount()) return false;
    return instances[instanceId].propertyId < _model.propertyCount();
}

std::string_view PropertyQuery::name(uint32_t instanceId) const
{
    const fvm::Instance* instances = _model.instanceData();
    if (!instances || instanceId >= _model.instanceCount()) return {};
    return _model.properties().name(instances[instanceId].propertyId);
}

bool PropertyQuery::getValue(uint32_t instanceId, std::string_view key,
                              std::string_view* out) const
{
    const fvm::Instance* instances = _model.instanceData();
    if (!instances || instanceId >= _model.instanceCount()) return false;
    return _model.properties().find(instances[instanceId].propertyId, key, out);
}

size_t PropertyQuery::valueCount(uint32_t instanceId) const
{
    const fvm::Instance* instances = _model.instanceData();
    if (!instances || instanceId >= _model.instanceCount()) return 0;
    return _model.properties().valueCount(instances[instanceId].propertyId);
}

fvm::PropertyStore::Value PropertyQuery::value(uint32_t instanceId, size_t index) const
{
    const fvm::Instance* instances = _model.instanceData();
    if (!instances || instanceId >= _model.instanceCount()) return {};
    return _model.properties().value(instances[instanceId].propertyId, index);
}
} // namespace gpu

