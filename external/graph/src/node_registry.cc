#include "graph/plugin/node_registry.h"
#include <exception>
#include <set>
#include <type_traits>

namespace graph {
namespace {
class OwnedNode final : public Node
{
public:
  OwnedNode(std::shared_ptr<void> owner, std::unique_ptr<Node> node)
    : owner_(std::move(owner))
    , node_(std::move(node))
  {}

  Status Configure(const ParameterMap& parameters) override
  {
    return node_->Configure(parameters);
  }

  Status Prepare(NodeContext& context) override
  {
    return node_->Prepare(context);
  }

  Status Start(NodeContext& context) override { return node_->Start(context); }

  Status Produce(NodeContext& context, OutputEmitter& outputs) override
  {
    return node_->Produce(context, outputs);
  }

  Status HandleData(PortId           input_port_id,
                    const BufferPtr& buffer,
                    NodeContext&     context,
                    OutputEmitter&   outputs) override
  {
    return node_->HandleData(input_port_id, buffer, context, outputs);
  }

  Status HandleEvent(PortId         input_port_id,
                     const Event&   event,
                     NodeContext&   context,
                     OutputEmitter& outputs) override
  {
    return node_->HandleEvent(input_port_id, event, context, outputs);
  }

  Status Pause(PauseMode mode, NodeContext& context) override
  {
    return node_->Pause(mode, context);
  }

  Status Resume(NodeContext& context) override
  {
    return node_->Resume(context);
  }

  Status Stop(StopReason reason, NodeContext& context) override
  {
    return node_->Stop(reason, context);
  }

private:
  std::shared_ptr<void> owner_;
  std::unique_ptr<Node> node_;
};
}   // namespace

Status NodeRegistry::Register(std::string type_name, Factory factory)
{
  NodeDescriptor descriptor;
  descriptor.type_name = std::move(type_name);
  return Register(std::move(descriptor), std::move(factory));
}

Status NodeRegistry::Register(NodeDescriptor descriptor, Factory factory)
{
  if (descriptor.type_name.empty() || !factory)
    return Status::Error(StatusCode::kInvalidArgument,
                         "node type and factory are required");
  if (descriptor.max_concurrency == 0)
    return Status::Error(StatusCode::kInvalidArgument,
                         "node max_concurrency must be positive");
  auto valid_enum = [](auto value, auto last) {
    using Enum = decltype(value);
    return static_cast<std::underlying_type_t<Enum>>(value) <=
           static_cast<std::underlying_type_t<Enum>>(last);
  };
  for (const auto mode : descriptor.supported_modes)
    if (!valid_enum(mode, ExecutionMode::kReducer))
      return Status::Error(StatusCode::kInvalidArgument,
                           "node has an invalid execution mode");
  for (const auto mode : descriptor.supported_pause_modes)
    if (!valid_enum(mode, PauseMode::kSafeHold))
      return Status::Error(StatusCode::kInvalidArgument,
                           "node has an invalid pause mode");
  if (!valid_enum(descriptor.threading_model, ThreadingModel::kConcurrent) ||
      !valid_enum(descriptor.dynamic_parameter_capability,
                  DynamicParameterCapability::kBetweenTasks))
    return Status::Error(StatusCode::kInvalidArgument,
                         "node descriptor has an invalid enum value");
  auto validate_ports = [](const auto& ports, const char* direction) {
    std::set<std::string> ids;
    for (const auto& port : ports) {
      if (port.port_id.empty())
        return Status::Error(StatusCode::kInvalidArgument,
                             std::string(direction) +
                               " port id must not be empty");
      if (!ids.insert(port.port_id).second)
        return Status::Error(StatusCode::kAlreadyExists,
                             std::string("duplicate ") + direction +
                               " port: " + port.port_id);
      for (const auto& cap : port.caps.types)
        if (cap.empty())
          return Status::Error(StatusCode::kInvalidArgument,
                               "port capability must not be empty");
    }
    return Status::Ok();
  };
  auto status = validate_ports(descriptor.inputs, "input");
  if (!status.IsOk()) return status;
  status = validate_ports(descriptor.outputs, "output");
  if (!status.IsOk()) return status;
  std::set<std::string> parameter_names;
  for (const auto& parameter : descriptor.parameters) {
    if (parameter.name.empty())
      return Status::Error(StatusCode::kInvalidArgument,
                           "parameter name must not be empty");
    if (!parameter_names.insert(parameter.name).second)
      return Status::Error(StatusCode::kAlreadyExists,
                           "duplicate parameter: " + parameter.name);
    if (!valid_enum(parameter.kind, ParameterKind::kObject))
      return Status::Error(StatusCode::kInvalidArgument,
                           "parameter has an invalid kind");
    const auto default_kind = ParameterKindOf(parameter.default_value);
    const bool default_matches =
      default_kind == ParameterKind::kNull ||
      default_kind == parameter.kind ||
      (parameter.kind == ParameterKind::kNumber &&
       default_kind == ParameterKind::kInteger);
    if (!default_matches)
      return Status::Error(StatusCode::kInvalidArgument,
                           "parameter default value has wrong kind: " +
                             parameter.name);
  }
  std::lock_guard<std::mutex> lock(mutex_);
  std::shared_ptr<void>       owner;
  const auto                  owner_iterator =
    registration_owners_.find(std::this_thread::get_id());
  if (owner_iterator != registration_owners_.end())
    owner = owner_iterator->second;
  const auto type_name = descriptor.type_name;
  const auto inserted  = entries_.emplace(
    type_name,
    Entry{std::move(factory), std::move(descriptor), std::move(owner)});
  if (!inserted.second)
    return Status::Error(StatusCode::kAlreadyExists,
                         "node type is already registered");
  return Status::Ok();
}

Status NodeRegistry::Unregister(const std::string& type_name)
{
  std::lock_guard<std::mutex> lock(mutex_);
  if (entries_.erase(type_name) == 0)
    return Status::Error(StatusCode::kNotFound,
                         "node type is not registered: " + type_name);
  return Status::Ok();
}

Status NodeRegistry::UnregisterOwned(const std::string&           type_name,
                                     const std::shared_ptr<void>& owner)
{
  std::lock_guard<std::mutex> lock(mutex_);
  const auto                  iterator = entries_.find(type_name);
  if (iterator == entries_.end())
    return Status::Error(StatusCode::kNotFound,
                         "node type is not registered: " + type_name);
  if (iterator->second.owner != owner)
    return Status::Error(StatusCode::kFailedPrecondition,
                         "node type is owned by another registration");
  entries_.erase(iterator);
  return Status::Ok();
}

bool NodeRegistry::Has(const std::string& type_name) const
{
  std::lock_guard<std::mutex> lock(mutex_);
  return entries_.find(type_name) != entries_.end();
}

StatusOr<std::unique_ptr<Node>> NodeRegistry::Create(
  const std::string& type_name) const
{
  Factory               factory;
  std::shared_ptr<void> owner;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto                  iterator = entries_.find(type_name);
    if (iterator == entries_.end())
      return Status::Error(StatusCode::kNotFound,
                           "node type is not registered: " + type_name);
    factory = iterator->second.factory;
    owner   = iterator->second.owner;
  }
  std::unique_ptr<Node> node;
  try {
    node = factory();
  }
  catch (const std::exception& exception) {
    return Status::Error(StatusCode::kInternal,
                         std::string("node factory threw: ") + exception.what());
  }
  catch (...) {
    return Status::Error(StatusCode::kInternal,
                         "node factory threw an unknown exception");
  }
  if (!node)
    return Status::Error(StatusCode::kInternal,
                         "node factory returned null: " + type_name);
  if (owner)
    return std::unique_ptr<Node>(
      std::make_unique<OwnedNode>(std::move(owner), std::move(node)));
  return node;
}

StatusOr<NodeDescriptor> NodeRegistry::Describe(
  const std::string& type_name) const
{
  std::lock_guard<std::mutex> lock(mutex_);
  const auto                  iterator = entries_.find(type_name);
  if (iterator == entries_.end())
    return Status::Error(StatusCode::kNotFound,
                         "node type is not registered: " + type_name);
  return iterator->second.descriptor;
}

std::vector<std::string> NodeRegistry::ListTypes() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<std::string>    result;
  result.reserve(entries_.size());
  for (const auto& entry : entries_) result.push_back(entry.first);
  return result;
}

void NodeRegistry::BeginOwnedRegistration(std::shared_ptr<void> owner)
{
  std::lock_guard<std::mutex> lock(mutex_);
  registration_owners_[std::this_thread::get_id()] = std::move(owner);
}

void NodeRegistry::EndOwnedRegistration()
{
  std::lock_guard<std::mutex> lock(mutex_);
  registration_owners_.erase(std::this_thread::get_id());
}

std::vector<std::string> NodeRegistry::TypesOwnedBy(
  const std::shared_ptr<void>& owner) const
{
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<std::string>    result;
  for (const auto& entry : entries_)
    if (entry.second.owner == owner) result.push_back(entry.first);
  return result;
}
}   // namespace graph
