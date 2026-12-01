// 流式视频分析流水线示例：source(产数) → decode(解码) → infer(推理) →
// osd(画框)。图拓扑从 pipeline.json 读取，节点在宿主进程内注册。
//
// 拓扑（见 pipeline.json）：
//
//   [main: 1个触发包] --> source --video/raw--> decode --video/frame--> infer
//   --video/frame--> osd
//                          (图内持续产数)      解码帧       (模拟NPU,
//                          画框并打印
//                                                           附检测框)
//                                                           (terminal: osd.out)
//
// - source 是图内自驱动数据源：收到一个触发 Buffer 后，在自己的 HandleData
//   里循环生成 1000 个码流包并持续 Push 给下游；下游队列满时 Push 阻塞，
//   背压直接作用在源节点上；
// - 各节点按 report_every 参数抽样打印自己看到的数据（产数/解码/推理/画框）；
// - 1000 个包发完后，source 通过 outputs.Complete() 自行发送 EOS，框架把它
//   沿 source→decode→infer→osd 自动传播；osd.out 关闭后触发
//   kAllRequiredEndOfStream 完成条件，Wait() 返回；
// - main 负责注册节点类型、从 JSON 加载图、发触发包和等待，不参与数据面。
//
// 构建并运行：
//   cmake -S . -B build && cmake --build build -j
//   ./build/examples/graph_streaming_example [pipeline.json 路径]
//   （默认加载 examples/streaming/pipeline.json，在仓库根目录执行即可）

#include "graph/model/graph_loader.h"
#include "graph/plugin/node_registry.h"
#include "graph/runtime/workflow_runtime.h"

#include <any>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace graph;

// 端口 id 按节点描述中的声明顺序从 1 开始编号；本示例每个节点只有一个
// 输出端口，因此输出端口固定是 1。
constexpr PortId kPortOut = 1;

constexpr int  kExpectedFrames  = 1000;
constexpr auto kWorkflowTimeout = std::chrono::seconds(30);

std::int64_t NowNs()
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
           std::chrono::steady_clock::now().time_since_epoch())
    .count();
}

// 读取可选参数：未提供时保持默认值，提供了但类型不对时返回错误。
Status ReadInt(const ParameterMap& parameters,
               const std::string&  name,
               std::int64_t*       value)
{
  const auto entry = parameters.find(name);
  if (entry == parameters.end()) return Status::Ok();
  const auto* parsed = entry->second.GetIf<std::int64_t>();
  if (!parsed)
    return Status::Error(StatusCode::kInvalidArgument,
                         name + " must be an integer");
  *value = *parsed;
  return Status::Ok();
}

Status ReadDouble(const ParameterMap& parameters,
                  const std::string&  name,
                  double*             value)
{
  const auto entry = parameters.find(name);
  if (entry == parameters.end()) return Status::Ok();
  const auto* parsed = entry->second.GetIf<double>();
  if (!parsed)
    return Status::Error(StatusCode::kInvalidArgument,
                         name + " must be a number");
  *value = *parsed;
  return Status::Ok();
}

Status ReadString(const ParameterMap& parameters,
                  const std::string&  name,
                  std::string*        value)
{
  const auto entry = parameters.find(name);
  if (entry == parameters.end()) return Status::Ok();
  const auto* parsed = entry->second.GetIf<std::string>();
  if (!parsed)
    return Status::Error(StatusCode::kInvalidArgument,
                         name + " must be a string");
  *value = *parsed;
  return Status::Ok();
}

// ---------------------------------------------------------------- source --
// 源节点：图内自驱动的数据源。框架在工作流进入 running 后调用 Produce，
// 每个 source 都有独立的 source task，不需要宿主逐个发送触发 Buffer。
class SourceNode final : public Node
{
public:
  Status HandleData(PortId,
                    const BufferPtr&,
                    NodeContext&,
                    OutputEmitter&) override
  {
    return Status::Error(StatusCode::kFailedPrecondition,
                         "source does not accept input buffers");
  }

  Status Configure(const ParameterMap& parameters) override
  {
    if (const auto status = ReadInt(parameters, "frame_count", &frame_count_);
        !status.IsOk())
      return status;
    if (const auto status = ReadInt(parameters, "packet_bytes", &packet_bytes_);
        !status.IsOk())
      return status;
    if (const auto status =
          ReadInt(parameters, "frame_interval_ms", &frame_interval_ms_);
        !status.IsOk())
      return status;
    if (const auto status = ReadInt(parameters, "report_every", &report_every_);
        !status.IsOk())
      return status;
    if (const auto status = ReadString(parameters, "stream_id", &stream_id_);
        !status.IsOk())
      return status;
    if (frame_count_ <= 0 || packet_bytes_ <= 0 || frame_interval_ms_ < 0 ||
        report_every_ <= 0)
      return Status::Error(
        StatusCode::kInvalidArgument,
        "frame_count/packet_bytes/report_every must be positive and "
        "frame_interval_ms non-negative");
    return Status::Ok();
  }

  Status Produce(NodeContext& context, OutputEmitter& outputs) override
  {
    for (std::int64_t sequence = 1; sequence <= frame_count_; ++sequence) {
      if (frame_interval_ms_ > 0)
        std::this_thread::sleep_for(
          std::chrono::milliseconds(frame_interval_ms_));
      Buffer packet;
      packet.type_id      = "video/raw";
      packet.stream_id    = stream_id_.empty() ? context.node_id() : stream_id_;
      packet.sequence     = static_cast<std::uint64_t>(sequence);
      packet.timestamp_ns = NowNs();
      // 模拟一个压缩码流包；真实实现里 payload 可以是自定义的码流结构体。
      packet.payload = std::vector<std::uint8_t>(
        static_cast<std::size_t>(packet_bytes_),
        static_cast<std::uint8_t>((sequence * 31) % 251));
      if (sequence % static_cast<std::uint64_t>(report_every_) == 0)
        std::cout << "source: generated packet #" << sequence << " ("
                  << packet_bytes_ << " bytes)\n";
      // 下游队列满时 Push 阻塞（kBlock 背压），源节点的产出速度被自动拉平。
      if (const auto status =
            outputs.Push(kPortOut, MakeBuffer(std::move(packet)));
          !status.IsOk())
        return status;
    }
    // 源节点自己结束流：EOS 沿 source.out → decode.in → ... → osd.out 传播。
    // 节点自行发过终结事件后，框架不会再向输出重复广播 EOS。
    return outputs.Complete(kPortOut);
  }

private:
  std::int64_t frame_count_       = kExpectedFrames;
  std::int64_t packet_bytes_      = 4096;
  std::int64_t frame_interval_ms_ = 0;
  std::int64_t report_every_      = 100;
  std::string  stream_id_;
};

// ---------------------------------------------------------------- decode --
// 解码节点：输入是 source 推来的"码流包"（payload = std::vector<uint8_t>），
// 输出解码后的视频帧：宽高/像素格式放在 metadata，像素放在 payload。
class DecodeNode final : public Node
{
public:
  Status Configure(const ParameterMap& parameters) override
  {
    if (const auto status = ReadInt(parameters, "width", &width_);
        !status.IsOk())
      return status;
    if (const auto status = ReadInt(parameters, "height", &height_);
        !status.IsOk())
      return status;
    if (const auto status = ReadInt(parameters, "decode_ms", &decode_ms_);
        !status.IsOk())
      return status;
    if (const auto status = ReadInt(parameters, "report_every", &report_every_);
        !status.IsOk())
      return status;
    if (width_ <= 0 || height_ <= 0 || report_every_ <= 0)
      return Status::Error(StatusCode::kInvalidArgument,
                           "width/height/report_every must be positive");
    return Status::Ok();
  }

  Status HandleData(PortId,
                    const BufferPtr& buffer,
                    NodeContext&,
                    OutputEmitter& outputs) override
  {
    const auto* packet =
      std::any_cast<std::vector<std::uint8_t>>(&buffer->payload);
    if (!packet)
      return Status::Error(StatusCode::kInvalidArgument,
                           "decode expects a byte-stream payload");

    // 模拟解码耗时；真实实现在这里调用硬解码器。
    std::this_thread::sleep_for(std::chrono::milliseconds(decode_ms_));

    Buffer frame;
    frame.type_id            = "video/frame";
    frame.stream_id          = buffer->stream_id;
    frame.sequence           = buffer->sequence;
    frame.timestamp_ns       = buffer->timestamp_ns;
    frame.metadata["width"]  = width_;
    frame.metadata["height"] = height_;
    frame.metadata["format"] = std::string("RGB");
    // std::any 可直接承载业务结构体；这里用定长字节序列模拟一帧像素。
    const auto frame_bytes =
      static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_) * 3;
    frame.payload = std::vector<std::uint8_t>(
      frame_bytes, static_cast<std::uint8_t>(buffer->sequence % 251));
    if (buffer->sequence % static_cast<std::uint64_t>(report_every_) == 0)
      std::cout << "decode: packet #" << buffer->sequence << " -> " << width_
                << "x" << height_ << " RGB frame (" << frame_bytes
                << " bytes)\n";
    return outputs.Push(kPortOut, MakeBuffer(std::move(frame)));
  }

private:
  std::int64_t width_        = 64;
  std::int64_t height_       = 36;
  std::int64_t decode_ms_    = 1;
  std::int64_t report_every_ = 100;
};

// ----------------------------------------------------------------- infer --
// 推理节点：输入解码后的帧，输出"同一帧 + metadata 里的检测框列表"。
// 不需要处理 EOS：所有输入都收到 EOS 后，框架自动向输出广播 EOS。
class InferNode final : public Node
{
public:
  Status Configure(const ParameterMap& parameters) override
  {
    if (const auto status = ReadDouble(
          parameters, "confidence_threshold", &confidence_threshold_);
        !status.IsOk())
      return status;
    if (const auto status = ReadInt(parameters, "inference_ms", &inference_ms_);
        !status.IsOk())
      return status;
    if (const auto status = ReadInt(parameters, "report_every", &report_every_);
        !status.IsOk())
      return status;
    if (report_every_ <= 0)
      return Status::Error(StatusCode::kInvalidArgument,
                           "report_every must be positive");
    return Status::Ok();
  }

  Status HandleData(PortId,
                    const BufferPtr& buffer,
                    NodeContext&,
                    OutputEmitter& outputs) override
  {
    // 模拟 NPU 推理耗时；infer 比 decode 慢，decode→infer 队列（容量 4，
    // kBlock）会填满并阻塞 decode，背压一路传导回 source 节点。
    std::this_thread::sleep_for(std::chrono::milliseconds(inference_ms_));

    const auto width  = MetaInt(buffer->metadata, "width", 64);
    const auto height = MetaInt(buffer->metadata, "height", 36);

    // 生成确定性的伪检测框：分数随帧号波动，低于阈值的会被过滤掉。
    ParameterArray detections;
    std::string    summary;
    const auto     try_add = [&](const char*   label,
                                 double        score,
                                 std::uint64_t salt) {
      if (score < confidence_threshold_) return;
      ParameterObject box;
      box["label"] = std::string(label);
      box["score"] = score;
      box["x"] =
        static_cast<std::int64_t>((buffer->sequence * 13 + salt) % (width / 2));
      box["y"] =
        static_cast<std::int64_t>((buffer->sequence * 7 + salt) % (height / 2));
      box["w"] = static_cast<std::int64_t>(12);
      box["h"] = static_cast<std::int64_t>(9);
      detections.push_back(ParameterValue(std::move(box)));
      char score_text[16];
      std::snprintf(score_text, sizeof(score_text), "%.2f", score);
      if (!summary.empty()) summary += ' ';
      summary += std::string(label) + "=" + score_text;
    };
    try_add("person", 0.45 + 0.05 * (buffer->sequence * 3 % 11), 0);
    try_add("vehicle", 0.40 + 0.05 * ((buffer->sequence * 7 + 5) % 11), 9);
    if (buffer->sequence % static_cast<std::uint64_t>(report_every_) == 0)
      std::cout << "infer: frame #" << buffer->sequence << " -> "
                << detections.size() << " box(es)"
                << (summary.empty() ? "" : ": " + summary) << '\n';

    // Buffer 是 shared_ptr<const Buffer>：附加结果必须复制一份再下发。
    // 真实实现应把像素放进 payload 内的 shared_ptr 共享，避免整帧拷贝。
    Buffer annotated                 = *buffer;
    annotated.metadata["detections"] = ParameterValue(std::move(detections));
    return outputs.Push(kPortOut, MakeBuffer(std::move(annotated)));
  }

private:
  static std::int64_t MetaInt(const ParameterMap& metadata,
                              const std::string&  name,
                              std::int64_t        fallback)
  {
    const auto entry = metadata.find(name);
    if (entry == metadata.end()) return fallback;
    const auto* parsed = entry->second.GetIf<std::int64_t>();
    return parsed ? *parsed : fallback;
  }

  double       confidence_threshold_ = 0.6;
  std::int64_t inference_ms_         = 2;
  std::int64_t report_every_         = 100;
};

// ------------------------------------------------------------------- osd --
// 叠加渲染节点：读取检测框并"画框"（按 report_every 抽样打印）。输出端口
// out 已声明但未连接；框架的 EOS 广播仍会关闭它，完成条件据此判定结束。
class OsdNode final : public Node
{
public:
  explicit OsdNode(std::atomic<int>* rendered)
    : rendered_(rendered)
  {}

  Status Configure(const ParameterMap& parameters) override
  {
    if (const auto status = ReadString(parameters, "box_color", &box_color_);
        !status.IsOk())
      return status;
    if (const auto status = ReadInt(parameters, "report_every", &report_every_);
        !status.IsOk())
      return status;
    if (report_every_ <= 0)
      return Status::Error(StatusCode::kInvalidArgument,
                           "report_every must be positive");
    return Status::Ok();
  }

  Status HandleData(PortId,
                    const BufferPtr& buffer,
                    NodeContext&,
                    OutputEmitter&) override
  {
    // 换成 kDropOldest/kLatest 等丢帧策略后，sequence 会出现空洞。
    const auto stream = buffer->stream_id.empty() ? "default" : buffer->stream_id;
    const auto previous = last_sequences_.find(stream);
    if (previous != last_sequences_.end() &&
        buffer->sequence != previous->second + 1)
      std::cout << "osd: " << stream << " frame gap after #" << previous->second << " (now #"
                << buffer->sequence << ")\n";
    last_sequences_[stream] = buffer->sequence;

    const auto* detections = ParameterArrayAt(buffer->metadata, "detections");
    const auto  boxes      = detections ? detections->size() : 0;
    total_boxes_ += static_cast<std::int64_t>(boxes);
    if (buffer->sequence % static_cast<std::uint64_t>(report_every_) == 0) {
      std::cout << "osd: frame #" << buffer->sequence << " drew " << boxes
                << " box(es)";
      for (std::size_t i = 0; i < boxes; ++i)
        std::cout << ' ' << DescribeBox((*detections)[i]);
      std::cout << " color=" << box_color_ << '\n';
    }
    ++*rendered_;
    return Status::Ok();
  }

  Status HandleEvent(PortId,
                     const Event& event,
                     NodeContext&,
                     OutputEmitter&) override
  {
    if (event.type == EventType::kEos)
      std::cout << "osd: end of stream, rendered " << *rendered_ << " frames, "
                << total_boxes_ << " boxes total\n";
    return Status::Ok();
  }

private:
  static const ParameterArray* ParameterArrayAt(const ParameterMap& metadata,
                                                const std::string&  name)
  {
    const auto entry = metadata.find(name);
    return entry == metadata.end() ? nullptr
                                   : entry->second.GetIf<ParameterArray>();
  }

  static std::string DescribeBox(const ParameterValue& box_value)
  {
    const auto* box = box_value.GetIf<ParameterObject>();
    if (!box) return "?";
    const auto find = [&box](const char* key) -> const ParameterValue* {
      const auto entry = box->find(key);
      return entry == box->end() ? nullptr : &entry->second;
    };
    std::string text = "[";
    if (const auto* label = find("label"))
      if (const auto* parsed = label->GetIf<std::string>()) text += *parsed;
    char score[16] = "?";
    if (const auto* value = find("score"))
      if (const auto* parsed = value->GetIf<double>())
        std::snprintf(score, sizeof(score), "%.2f", *parsed);
    text += " ";
    text += score;
    const auto corner = [&find](const char* key) -> std::int64_t {
      if (const auto* value = find(key))
        if (const auto* parsed = value->GetIf<std::int64_t>()) return *parsed;
      return 0;
    };
    text += " @(" + std::to_string(corner("x")) + "," +
            std::to_string(corner("y")) + ") " + std::to_string(corner("w")) +
            "x" + std::to_string(corner("h")) + "]";
    return text;
  }

  std::atomic<int>* rendered_;
  std::map<std::string, std::uint64_t> last_sequences_;
  std::int64_t      total_boxes_   = 0;
  std::int64_t      report_every_  = 100;
  std::string       box_color_     = "green";
};

}   // namespace

int main(int argc, char** argv)
{
  using namespace graph;
  using namespace std::chrono_literals;

  // 图拓扑从 JSON 读取；路径来自命令行参数，默认加载仓库根目录相对路径。
  const std::string pipeline_path =
    argc > 1 ? argv[1] : "examples/streaming/pipeline.json";

  // 1. 注册节点类型；descriptor 用于自省（graph_inspect）和参数/端口校验。
  NodeRegistry registry;

  NodeDescriptor source_descriptor;
  source_descriptor.type_name       = "demo.source";
  source_descriptor.description     = "Generates a burst of stream packets";
  source_descriptor.is_source        = true;
  source_descriptor.supported_modes = {ExecutionMode::kStreaming};
  source_descriptor.outputs.push_back({"out", Caps{{"video/raw"}}});
  source_descriptor.parameters.push_back(
    {"frame_count",
     ParameterKind::kInteger,
     false,
     static_cast<std::int64_t>(kExpectedFrames),
     "Number of packets to generate per trigger"});
  source_descriptor.parameters.push_back({"packet_bytes",
                                          ParameterKind::kInteger,
                                          false,
                                          static_cast<std::int64_t>(4096),
                                          "Simulated packet size in bytes"});
  source_descriptor.parameters.push_back(
    {"frame_interval_ms",
     ParameterKind::kInteger,
     false,
     static_cast<std::int64_t>(0),
     "Optional pacing between packets; 0 means as fast as backpressure "
     "allows"});
  source_descriptor.parameters.push_back(
    {"report_every",
     ParameterKind::kInteger,
     false,
     static_cast<std::int64_t>(100),
     "Print one line every N generated packets"});
  source_descriptor.parameters.push_back(
    {"stream_id",
     ParameterKind::kString,
     false,
     std::string(),
     "Stream identifier; defaults to the source node id"});
  if (!registry
         .Register(std::move(source_descriptor),
                   [] { return std::make_unique<SourceNode>(); })
         .IsOk())
    return 1;

  NodeDescriptor decode_descriptor;
  decode_descriptor.type_name   = "demo.decoder";
  decode_descriptor.description = "Decodes byte-stream packets into RGB frames";
  decode_descriptor.supported_modes = {ExecutionMode::kStreaming};
  decode_descriptor.inputs.push_back({"in", true, Caps{{"video/raw"}}});
  decode_descriptor.outputs.push_back({"out", Caps{{"video/frame"}}});
  decode_descriptor.parameters.push_back({"width",
                                          ParameterKind::kInteger,
                                          false,
                                          static_cast<std::int64_t>(64),
                                          "Decoded frame width in pixels"});
  decode_descriptor.parameters.push_back({"height",
                                          ParameterKind::kInteger,
                                          false,
                                          static_cast<std::int64_t>(36),
                                          "Decoded frame height in pixels"});
  decode_descriptor.parameters.push_back(
    {"decode_ms",
     ParameterKind::kInteger,
     false,
     static_cast<std::int64_t>(1),
     "Simulated decode latency in milliseconds"});
  decode_descriptor.parameters.push_back(
    {"report_every",
     ParameterKind::kInteger,
     false,
     static_cast<std::int64_t>(100),
     "Print one line every N decoded frames"});
  if (!registry
         .Register(std::move(decode_descriptor),
                   [] { return std::make_unique<DecodeNode>(); })
         .IsOk())
    return 1;

  NodeDescriptor infer_descriptor;
  infer_descriptor.type_name   = "demo.infer";
  infer_descriptor.description = "Attaches simulated detection boxes to frames";
  infer_descriptor.supported_modes = {ExecutionMode::kStreaming};
  infer_descriptor.inputs.push_back({"in", true, Caps{{"video/frame"}}});
  infer_descriptor.outputs.push_back({"out", Caps{{"video/frame"}}});
  infer_descriptor.parameters.push_back(
    {"confidence_threshold",
     ParameterKind::kNumber,
     false,
     0.6,
     "Boxes scoring below this are dropped"});
  infer_descriptor.parameters.push_back(
    {"inference_ms",
     ParameterKind::kInteger,
     false,
     static_cast<std::int64_t>(2),
     "Simulated inference latency in milliseconds"});
  infer_descriptor.parameters.push_back(
    {"report_every",
     ParameterKind::kInteger,
     false,
     static_cast<std::int64_t>(100),
     "Print one line every N inferred frames"});
  if (!registry
         .Register(std::move(infer_descriptor),
                   [] { return std::make_unique<InferNode>(); })
         .IsOk())
    return 1;

  NodeDescriptor osd_descriptor;
  osd_descriptor.type_name       = "demo.osd";
  osd_descriptor.description     = "Draws detection boxes and prints a summary";
  osd_descriptor.supported_modes = {ExecutionMode::kStreaming};
  osd_descriptor.inputs.push_back({"in", true, Caps{{"video/frame"}}});
  osd_descriptor.outputs.push_back({"out", Caps{{"video/frame"}}});
  osd_descriptor.parameters.push_back({"box_color",
                                       ParameterKind::kString,
                                       false,
                                       std::string("green"),
                                       "Color used when drawing boxes"});
  osd_descriptor.parameters.push_back({"report_every",
                                       ParameterKind::kInteger,
                                       false,
                                       static_cast<std::int64_t>(100),
                                       "Print one line every N frames"});
  std::atomic<int> rendered{0};
  if (!registry
         .Register(std::move(osd_descriptor),
                   [&] { return std::make_unique<OsdNode>(&rendered); })
         .IsOk())
    return 1;

  // 2. 订阅带外消息：工作流状态和节点错误不经过数据管道。
  MessageBus bus;
  auto       state_subscription = bus.Subscribe(
    "workflow/state", SubscriptionOptions{}, [](const Message& message) {
      const auto state = message.attributes.find("state");
      if (state != message.attributes.end())
        std::cout << "[bus] workflow state: "
                  << *state->second.GetIf<std::string>() << '\n';
    });
  auto error_subscription = bus.Subscribe(
    "node/error", SubscriptionOptions{}, [](const Message& message) {
      std::cerr << "[bus] node error on '" << message.node_id
                << "': " << message.status.Message() << '\n';
    });
  if (!state_subscription.ok() || !error_subscription.ok()) return 1;

  // 3. 从 JSON 加载图拓扑并校验。流式节点不写 depends_on，会在 Start() 时 
  //    一起启动（原因见本目录 README），节点间的节奏由 Edge 队列/背压决定。
  //    参数、端口 caps 和完成条件都会对照节点 descriptor 严格校验。
  auto loaded = GraphLoader().LoadJsonFile(pipeline_path);
  if (!loaded.ok()) {
    std::cerr << "load pipeline failed: " << loaded.status().Message() << '\n';
    return 1;
  }
  std::int64_t expected_rendered = 0;
  for (const auto& node : loaded.value().nodes) {
    if (node.type_name != "demo.source") continue;
    const auto parameter = node.parameters.find("frame_count");
    if (parameter == node.parameters.end()) {
      expected_rendered += kExpectedFrames;
      continue;
    }
    if (const auto* count = parameter->second.GetIf<std::int64_t>())
      expected_rendered += *count;
  }

  // 4. 创建并启动工作流。
  GraphController controller(registry, bus);
  auto workflow_result = controller.Create(std::move(loaded).value());
  if (!workflow_result.ok()) {
    std::cerr << "create failed: " << workflow_result.status().Message()
              << '\n';
    return 1;
  } 
  auto workflow = std::move(workflow_result).value();
  if (const auto status = workflow->Start(); !status.IsOk()) {
    std::cerr << "start failed: " << status.Message() << '\n';
    return 1;
  }

  // 5. 等待完成：每个 source 自动运行，发完数据后框架发送 EOS 并传播到 osd.out，
  //    完成条件满足后 Wait 返回。
  if (const auto status =
        workflow->Wait(std::chrono::steady_clock::now() + kWorkflowTimeout);
      !status.IsOk()) {
    std::cerr << "workflow did not complete: " << status.Message() << '\n';
    workflow->Stop(StopReason::kFailure);
    return 1;
  }
  std::cout << "workflow completed\n";

  workflow->Stop(StopReason::kCompleted);
  bus.Drain(std::chrono::steady_clock::now() + 1s);
  return rendered.load() == expected_rendered &&
             workflow->state() == WorkflowState::kCompleted
           ? 0
           : 1;
}
