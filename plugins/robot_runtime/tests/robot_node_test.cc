// 机器人节点联调控制台。open 建立共享会话后，可逐条调用已加载的 Graph 插件。
// 例如执行 move_l 时，输入线程仍可接收命令，随后用 wait 收取运动结果。
#include <pthread.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <future>
#include <iostream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>

#include "graph/plugin/plugin_loader.h"
#include "graph/runtime/runtime_context.h"
#include "hardware_test_parameters.h"

namespace {
using Json = nlohmann::json;
using namespace std::chrono_literals;

// 0
// 表示继续运行，首个退出信号的编号用于计算进程退出码。信号处理函数只使用无锁原子操作访问它。
std::atomic<int> interrupted{0};
static_assert(std::atomic<int>::is_always_lock_free,
              "signal flag must be lock-free");
pthread_t input_thread;

void Interrupt(int signal) {
  // 只处理首次信号，避免下面转发给输入线程的信号再次触发关闭和转发。
  int previous = 0;
  if (!interrupted.compare_exchange_strong(previous, signal)) return;
  const int saved_errno = errno;
  // 关闭标准输入使后续读取结束。若信号落在其他线程，转发信号可唤醒已阻塞在
  // getline 的输入线程。 保留被中断代码的 errno，会话清理由主循环退出后完成。
  ::close(STDIN_FILENO);
  pthread_kill(input_thread, signal);
  errno = saved_errno;
}

// 将 Graph 的错误码和消息交给调用方的异常处理逻辑。
void Check(const graph::Status& status) {
  if (!status.IsOk()) {
    throw std::runtime_error(
        "code=" + std::to_string(static_cast<int>(status.Code())) + " " +
        status.Message());
  }
}

// 一次调用的最终状态（含清理结果）及最近一次输出的 JSON 载荷，供控制台打印。
struct Result {
  graph::Status status;
  std::string payload;
};

// SDK 回调传入的是临时字节视图，按实际长度复制，使回调返回后仍能打印载荷。
graph_status_code CopyPayload(void* destination, uint32_t,
                              const graph_buffer_view_v1* buffer) {
  if (buffer->payload_type != GRAPH_PAYLOAD_PARAMETER_JSON)
    return GRAPH_STATUS_INVALID_ARGUMENT;
  static_cast<std::string*>(destination)
      ->assign(reinterpret_cast<const char*>(buffer->payload.data),
               buffer->payload.size);
  return GRAPH_STATUS_OK;
}

// 在当前线程同步执行已启动的节点。运动节点会等到运动成功完成或返回错误。
Result Invoke(graph::Node& node, const std::string& name,
              graph::NodeContext& context) {
  Result result;
  // 控制台只展示数据载荷。流结束等事件由第二个回调接收并直接返回成功。
  graph::OutputEmitter output(
      [&](graph::PortId port, graph::BufferPtr buffer) {
        return graph::sdk::EmitBuffer(CopyPayload, &result.payload, port,
                                      std::move(buffer));
      },
      [](graph::PortId, const graph::Event&) { return graph::Status::Ok(); });
  if (name == "read_state") {
    // 状态源主动产生快照。Prepare 已将本次采样限制为一帧。
    result.status = node.Produce(context, output);
  } else {
    // 命令节点从输入端口 1 接收一次空对象 {}
    // 作为触发，运动目标由本次命令的参数提供。
    graph::Buffer trigger;
    trigger.type_id = "test.trigger";
    trigger.payload = graph::ParameterValue(graph::ParameterMap{});
    result.status = node.HandleData(1, graph::MakeBuffer(std::move(trigger)),
                                    context, output);
  }
  // 执行回调返回后按结果结束节点生命周期。若清理也失败，保留执行消息并报告清理错误码。
  const auto cleanup =
      node.Stop(result.status.IsOk() ? graph::StopReason::kCompleted
                                     : graph::StopReason::kFailure,
                context);
  if (!cleanup.IsOk()) {
    result.status = graph::Status::Error(
        cleanup.Code(),
        result.status.Message() + " node cleanup: " + cleanup.Message());
  }
  return result;
}

// 一次控制台会话负责加载插件、维持机器人控制权，并管理一个待收取结果的后台任务。
class Session {
 public:
  Session(const std::string& endpoint, const std::string& robot_id,
          const std::filesystem::path& plugins, int move_timeout_ms)
      : connection_{{"endpoint", endpoint},
                    {"robot_id", robot_id},
                    {"move_timeout_ms", move_timeout_ms}},
        loader_(registry_) {
    // 按 <节点名>/<版本>/manifest.json 发现插件，并加载同目录的 <节点名>.so。
    // 顶层 lib 存放各节点共用的动态库，扫描节点包时跳过。
    for (const auto& package : std::filesystem::directory_iterator(plugins)) {
      if (!package.is_directory() || package.path().filename() == "lib")
        continue;
      const auto name = package.path().filename().string();
      for (const auto& version : std::filesystem::directory_iterator(package)) {
        if (!std::filesystem::is_regular_file(version.path() / "manifest.json"))
          continue;
        Check(loader_.Load((version.path() / (name + ".so")).string(), name,
                           version.path().filename()));
      }
    }
    if (!registry_.Has("read_state"))
      throw std::runtime_error("read_state plugin missing");
  }

  // 分派一条控制台命令。返回 true 继续读下一条，返回 false
  // 让主循环退出并关闭会话。
  bool Handle(const std::string& name, const std::string& arguments) {
    if (name == "open" || name == "wait" || name == "quit") {
      if (!arguments.empty())
        throw std::invalid_argument(name + " takes no arguments");
      if (name == "quit") return false;
      if (name == "wait") {
        // 每次最多等一秒。若仍为 PENDING，后台任务沿用原来的截止时间继续执行。
        if (!pending_.valid()) throw std::runtime_error("no pending node");
        if (pending_.wait_for(1s) == std::future_status::ready)
          FinishPending();
        else
          std::cout << "PENDING " << pending_name_ << std::endl;
      } else {
        // open 保留一个已准备好的 read_state
        // 节点来维持共享会话和租约，此处不调用 Produce 采样。
        if (keeper_) throw std::runtime_error("session already open");
        keeper_ = Prepare("read_state", {{"samples", 1}});
        std::cout << "OK open" << std::endl;
      }
      return true;
    }
    if (!keeper_)
      throw std::runtime_error("type open to acquire control and power on");
    if (!registry_.Has(name)) throw std::invalid_argument("unknown node");

    // 运动、运行程序和等待 DI
    // 都可能耗时。后台结果被收取前，仍可执行查询、暂停、恢复和停止节点。
    const bool background = name == "move_j" || name == "move_l" ||
                            name == "move_c" || name == "run_program" ||
                            name == "wait_di";
    if (pending_.valid() && name != "read_state" && name != "io_read" &&
        name != "read_alarms" && name != "hold" && name != "resume" &&
        name != "stop")
      throw std::runtime_error("use wait to collect " + pending_name_ +
                               " before this command");

    // 带参数时直接解析行内
    // JSON。只输入节点名时按提示填写，放弃发送可返回命令循环。
    Json parameters;
    if (!arguments.empty())
      parameters = Json::parse(arguments);
    else if (!ReadHardwareParameters(name, std::cin, std::cout, parameters))
      return !std::cin.eof() && !interrupted;
    if (interrupted) return false;
    auto node = Prepare(name, std::move(parameters));
    if (background) {
      // 后台线程持有节点，并与会话共享取消令牌。STARTED
      // 表示已启动后台调用，最终结果由 wait 收取。
      cancel_ = std::make_shared<graph::CancellationToken>();
      pending_ = std::async(std::launch::async,
                            [node = std::move(node), name, cancel = cancel_] {
                              graph::RuntimeContext context(
                                  "hardware-test", name, cancel.get(), nullptr);
                              return Invoke(*node, name, context);
                            });
      pending_name_ = name;
      std::cout << "STARTED " << name << std::endl;
    } else {
      // stop
      // 先执行设备停止命令，再取消后台回调，以覆盖停止请求到达时仍在准备运动的情况。
      // 即使前台调用抛出异常，也要通知后台任务取消。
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

  // quit、输入结束或收到信号时，先取消并等待后台任务收尾，再释放维持会话的节点。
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

  // 累计记录会话中是否出现过错误，供 main 决定最终退出码。
  bool failed = false;

 private:
  // 为每条命令创建独立的节点实例。连接参数统一取自启动命令，以便各节点复用同一会话。
  std::unique_ptr<graph::Node> Prepare(const std::string& name,
                                       Json parameters) {
    if (!parameters.is_object() || parameters.contains("grpc") ||
        parameters.contains("resource"))
      throw std::invalid_argument(
          "expected an object with node parameters; connection is fixed");
    // 控制台一次只展示一帧状态，停止命令则要求参数中明确给出停止模式。
    if (name == "read_state") {
      if (parameters.contains("samples") && parameters.at("samples") != 1)
        throw std::invalid_argument(
            "this console reads one snapshot per command");
      parameters["samples"] = 1;
    }
    if (name == "stop" && !parameters.contains("mode"))
      throw std::invalid_argument(
          "supply stop mode explicitly (0 = controlled)");
    parameters["grpc"] = connection_;
    // 将 JSON 转为 Graph 参数，依次配置、准备并启动节点，之后才可调用 Produce
    // 或 HandleData。
    const auto json = parameters.dump();
    auto node = registry_.Create(name);
    Check(node.status());
    Check((*node)->Configure(graph::sdk::ParseParametersFromJson(
        {reinterpret_cast<const uint8_t*>(json.data()), json.size()})));
    Check((*node)->Prepare(foreground_));
    Check((*node)->Start(foreground_));
    return std::move(node).value();
  }

  // 后台任务响应本会话的取消请求时显示 CANCELLED，其他失败记入会话退出状态。
  void Report(const std::string& name, const Result& result) {
    if (result.status.IsOk()) {
      std::cout << "OK " << name << ' ' << result.payload << std::endl;
    } else if (result.status.Code() == graph::StatusCode::kCancelled &&
               name == pending_name_ && cancel_ && cancel_->IsCancelled()) {
      std::cout << "CANCELLED " << name << ' ' << result.status.Message()
                << std::endl;
    } else {
      failed = true;
      std::cerr << "ERROR " << name
                << " code=" << static_cast<int>(result.status.Code()) << ' '
                << result.status.Message() << " [" << __FILE__ << ':'
                << __LINE__ << ']' << std::endl;
    }
  }

  // get 收取结果或重新抛出后台异常。先报告结果，再释放 Report
  // 识别主动取消所需的令牌。
  void FinishPending() {
    try {
      Report(pending_name_, pending_.get());
    } catch (const std::exception& error) {
      failed = true;
      std::cerr << "ERROR " << pending_name_ << ' ' << error.what() << " ["
                << __FILE__ << ':' << __LINE__ << ']' << std::endl;
    }
    cancel_.reset();
  }

  Json connection_;
  graph::NodeRegistry registry_;
  graph::PluginLoader loader_;
  graph::NodeContext
      foreground_;  // 输入线程准备节点、执行前台命令和关闭会话时使用的上下文。
  std::unique_ptr<graph::Node>
      keeper_;  // 从 open 持有到 Close，使两条命令之间也保有共享会话。
  std::shared_ptr<graph::CancellationToken> cancel_;
  std::future<Result> pending_;
  std::string pending_name_;
};
}  // namespace

int main(int argc, char** argv) {
  // 三个位置参数依次指定服务地址、机器人 ID
  // 和插件目录，末尾可追加运动超时选项。
  if (argc != 4 && (argc != 6 || std::string(argv[4]) != "--move-timeout-ms")) {
    std::cerr << "Usage: robot-node-test ENDPOINT ROBOT_ID PLUGIN_DIRECTORY "
                 "[--move-timeout-ms MILLISECONDS]\n"
              << "Move timeout: 1..3600000 ms, default 30000 ms.\n";
    return 2;
  }
  // 记下负责读取标准输入的主线程，在启动后台任务之前安装信号处理函数。
  input_thread = pthread_self();
  struct sigaction action{};
  action.sa_handler = Interrupt;
  sigemptyset(&action.sa_mask);
  sigaction(SIGINT, &action, nullptr);
  sigaction(SIGTERM, &action, nullptr);
  try {
    int move_timeout_ms = 30000;
    if (argc == 6) {
      // 要求整个字符串都是有效的整数，并检查毫秒数是否落在插件允许的范围内。
      const std::string value = argv[5];
      const auto parsed = std::from_chars(
          value.data(), value.data() + value.size(), move_timeout_ms);
      if (parsed.ec != std::errc{} ||
          parsed.ptr != value.data() + value.size() || move_timeout_ms < 1 ||
          move_timeout_ms > 3600000) {
        throw std::invalid_argument(
            "--move-timeout-ms must be an integer in [1, 3600000]");
      }
    }
    Session session(argv[1], argv[2], argv[3], move_timeout_ms);
    std::cout << "Endpoint " << argv[1] << " robot " << argv[2]
              << ". Move timeout " << move_timeout_ms
              << " ms. Type open to acquire API control and power on, then "
                 "NODE [JSON], wait, or quit."
              << std::endl;
    std::string line;
    while (!interrupted && std::getline(std::cin, line)) {
      // 首个词是命令名，剩余部分整体交给 JSON 解析器，以保留字符串值中的空格。
      std::istringstream input(line);
      std::string name, arguments;
      if (!(input >> name)) continue;
      std::getline(input >> std::ws, arguments);
      try {
        if (!session.Handle(name, arguments)) break;
      } catch (const std::exception& error) {
        // 单条命令出错时立即报告，保留会话供用户继续查询或发送其他命令。
        session.failed = true;
        std::cerr << "ERROR " << name << ' ' << error.what() << " [" << __FILE__
                  << ':' << __LINE__ << ']' << std::endl;
      }
    }
    session.Close();
    std::cout << "OK quit" << std::endl;
    // 清理成功后优先返回信号退出码。普通退出时，0 表示成功，1
    // 表示会话中出现过错误。
    if (interrupted) return 128 + interrupted;
    return session.failed ? 1 : 0;
  } catch (const std::exception& error) {
    std::cerr << "ERROR " << error.what() << " [" << __FILE__ << ':' << __LINE__
              << ']' << std::endl;
    return 1;
  }
}
