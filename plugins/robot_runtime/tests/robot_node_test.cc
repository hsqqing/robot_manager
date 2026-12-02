#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <future>
#include <iostream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>

#include <pthread.h>
#include <unistd.h>

#include "graph/plugin/plugin_loader.h"
#include "graph/runtime/runtime_context.h"
#include "hardware_test_parameters.h"

namespace {
using Json = nlohmann::json;
using namespace std::chrono_literals;

std::atomic<int> interrupted{0};
static_assert(std::atomic<int>::is_always_lock_free, "signal flag must be lock-free");
pthread_t input_thread;

void Interrupt(int signal) {
  int previous = 0;
  if (!interrupted.compare_exchange_strong(previous, signal)) return;
  const int saved_errno = errno;
  // End both a future read and a getline already blocked on the input thread.
  ::close(STDIN_FILENO);
  pthread_kill(input_thread, signal);
  errno = saved_errno;
}

void Check(const graph::Status& status) {
  if (!status.IsOk()) {
    throw std::runtime_error("code=" + std::to_string(static_cast<int>(status.Code())) +
                             " " + status.Message());
  }
}

struct Result {
  graph::Status status;
  std::string payload;
};

graph_status_code CopyPayload(void* destination, uint32_t, const graph_buffer_view_v1* buffer) {
  if (buffer->payload_type != GRAPH_PAYLOAD_PARAMETER_JSON) return GRAPH_STATUS_INVALID_ARGUMENT;
  static_cast<std::string*>(destination)->assign(
      reinterpret_cast<const char*>(buffer->payload.data), buffer->payload.size);
  return GRAPH_STATUS_OK;
}

Result Invoke(graph::Node& node, const std::string& name, graph::NodeContext& context) {
  Result result;
  graph::OutputEmitter output(
      [&](graph::PortId port, graph::BufferPtr buffer) {
        return graph::sdk::EmitBuffer(CopyPayload, &result.payload, port, std::move(buffer));
      },
      [](graph::PortId, const graph::Event&) { return graph::Status::Ok(); });
  if (name == "read_state") {
    result.status = node.Produce(context, output);
  } else {
    graph::Buffer trigger;
    trigger.type_id = "test.trigger";
    trigger.payload = graph::ParameterValue(graph::ParameterMap{});
    result.status = node.HandleData(1, graph::MakeBuffer(std::move(trigger)), context, output);
  }
  const auto cleanup = node.Stop(result.status.IsOk() ? graph::StopReason::kCompleted
                                                       : graph::StopReason::kFailure, context);
  if (!cleanup.IsOk()) {
    result.status = graph::Status::Error(cleanup.Code(), result.status.Message() +
                                                         " node cleanup: " + cleanup.Message());
  }
  return result;
}

class Session {
 public:
  Session(const std::string& endpoint, const std::string& robot_id,
          const std::filesystem::path& plugins)
      : connection_{{"endpoint", endpoint}, {"robot_id", robot_id}}, loader_(registry_) {
    for (const auto& package : std::filesystem::directory_iterator(plugins)) {
      if (!package.is_directory() || package.path().filename() == "lib") continue;
      const auto name = package.path().filename().string();
      for (const auto& version : std::filesystem::directory_iterator(package)) {
        if (!std::filesystem::is_regular_file(version.path() / "manifest.json")) continue;
        Check(loader_.Load((version.path() / (name + ".so")).string(), name,
                           version.path().filename()));
      }
    }
    if (!registry_.Has("read_state")) throw std::runtime_error("read_state plugin missing");
  }

  bool Handle(const std::string& name, const std::string& arguments) {
    if (name == "open" || name == "wait" || name == "quit") {
      if (!arguments.empty()) throw std::invalid_argument(name + " takes no arguments");
      if (name == "quit") return false;
      if (name == "wait") {
        if (!pending_.valid()) throw std::runtime_error("no pending node");
        if (pending_.wait_for(1s) == std::future_status::ready) FinishPending();
        else std::cout << "PENDING " << pending_name_ << std::endl;
      } else {
        if (keeper_) throw std::runtime_error("session already open");
        keeper_ = Prepare("read_state", {{"samples", 1}});
        std::cout << "OK open" << std::endl;
      }
      return true;
    }
    if (!keeper_) throw std::runtime_error("type open to acquire control and power on");
    if (!registry_.Has(name)) throw std::invalid_argument("unknown node");

    const bool background = name == "move_j" || name == "move_l" || name == "move_c" ||
                            name == "run_program" || name == "wait_di";
    if (pending_.valid() && name != "read_state" && name != "io_read" && name != "read_alarms" &&
        name != "hold" && name != "resume" && name != "stop")
      throw std::runtime_error("use wait to collect " + pending_name_ + " before this command");

    Json parameters;
    if (!arguments.empty()) parameters = Json::parse(arguments);
    else if (!ReadHardwareParameters(name, std::cin, std::cout, parameters))
      return !std::cin.eof() && !interrupted;
    if (interrupted) return false;
    auto node = Prepare(name, std::move(parameters));
    if (background) {
      cancel_ = std::make_shared<graph::CancellationToken>();
      pending_ = std::async(std::launch::async, [node = std::move(node), name, cancel = cancel_] {
        graph::RuntimeContext context("hardware-test", name, cancel.get(), nullptr);
        return Invoke(*node, name, context);
      });
      pending_name_ = name;
      std::cout << "STARTED " << name << std::endl;
    } else {
      // Dispatch the actual Stop node first. Then cancel the pending callback
      // in case it was still preparing a motion when Stop reached the server.
      const auto cancel_after_stop = name == "stop" ? cancel_ : nullptr;
      try {
        Report(name, Invoke(*node, name, foreground_));
      } catch (...) {
        if (cancel_after_stop) cancel_after_stop->Cancel();
        throw;
      }
      if (cancel_after_stop) cancel_after_stop->Cancel();
    }
    return true;
  }

  void Close() {
    if (pending_.valid()) {
      cancel_->Cancel();
      FinishPending();
    }
    if (keeper_) {
      const auto status = keeper_->Stop(graph::StopReason::kUser, foreground_);
      keeper_.reset();
      Check(status);
    }
  }

  bool failed = false;

 private:
  std::unique_ptr<graph::Node> Prepare(const std::string& name, Json parameters) {
    if (!parameters.is_object() || parameters.contains("grpc") || parameters.contains("resource"))
      throw std::invalid_argument("expected an object with node parameters; connection is fixed");
    if (name == "read_state") {
      if (parameters.contains("samples") && parameters.at("samples") != 1)
        throw std::invalid_argument("this console reads one snapshot per command");
      parameters["samples"] = 1;
    }
    if (name == "stop" && !parameters.contains("mode"))
      throw std::invalid_argument("supply stop mode explicitly (0 = controlled)");
    parameters["grpc"] = connection_;
    const auto json = parameters.dump();
    auto node = registry_.Create(name);
    Check(node.status());
    Check((*node)->Configure(graph::sdk::ParseParametersFromJson(
        {reinterpret_cast<const uint8_t*>(json.data()), json.size()})));
    Check((*node)->Prepare(foreground_));
    Check((*node)->Start(foreground_));
    return std::move(node).value();
  }

  void Report(const std::string& name, const Result& result) {
    if (result.status.IsOk()) {
      std::cout << "OK " << name << ' ' << result.payload << std::endl;
    } else if (result.status.Code() == graph::StatusCode::kCancelled && name == pending_name_ &&
               cancel_ && cancel_->IsCancelled()) {
      std::cout << "CANCELLED " << name << ' ' << result.status.Message() << std::endl;
    } else {
      failed = true;
      std::cerr << "ERROR " << name << " code=" << static_cast<int>(result.status.Code())
                << ' ' << result.status.Message() << std::endl;
    }
  }

  void FinishPending() {
    try {
      Report(pending_name_, pending_.get());
    } catch (const std::exception& error) {
      failed = true;
      std::cerr << "ERROR " << pending_name_ << ' ' << error.what() << std::endl;
    }
    cancel_.reset();
  }

  Json connection_;
  graph::NodeRegistry registry_;
  graph::PluginLoader loader_;
  graph::NodeContext foreground_;
  std::unique_ptr<graph::Node> keeper_;
  std::shared_ptr<graph::CancellationToken> cancel_;
  std::future<Result> pending_;
  std::string pending_name_;
};
}  // namespace

int main(int argc, char** argv) {
  if (argc != 4) {
    std::cerr << "Usage: robot-node-test ENDPOINT ROBOT_ID PLUGIN_DIRECTORY\n";
    return 2;
  }
  input_thread = pthread_self();
  struct sigaction action {};
  action.sa_handler = Interrupt;
  sigemptyset(&action.sa_mask);
  sigaction(SIGINT, &action, nullptr);
  sigaction(SIGTERM, &action, nullptr);
  try {
    Session session(argv[1], argv[2], argv[3]);
    std::cout << "Endpoint " << argv[1] << " robot " << argv[2]
              << ". Type open to acquire API control and power on, then NODE [JSON], wait, or quit."
              << std::endl;
    std::string line;
    while (!interrupted && std::getline(std::cin, line)) {
      std::istringstream input(line);
      std::string name, arguments;
      if (!(input >> name)) continue;
      std::getline(input >> std::ws, arguments);
      try {
        if (!session.Handle(name, arguments)) break;
      } catch (const std::exception& error) {
        session.failed = true;
        std::cerr << "ERROR " << name << ' ' << error.what() << std::endl;
      }
    }
    session.Close();
    std::cout << "OK quit" << std::endl;
    if (interrupted) return 128 + interrupted;
    return session.failed ? 1 : 0;
  } catch (const std::exception& error) {
    std::cerr << "ERROR " << error.what() << std::endl;
    return 1;
  }
}
