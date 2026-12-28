// rex::deko3d (from nfsmw-nx): the shader compile worker. See rex/ui/deko3d/compiler.h.

#include <rex/ui/deko3d/compiler.h>

#include <rex/ui/deko3d/core.h>
#include "uam_api.h"

#include <switch.h>

#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>

namespace rex::deko3d {

namespace {
constexpr size_t kStack = 8u << 20;
constexpr int kPriority = 0x3B;

// A shader that uses what the game's do (a UBO, a texture, a dynamic loop), to know at start that uam works here.
constexpr char kSelfTest[] = R"(#version 460
layout(std140, binding = 0) uniform Block { vec4 v[4]; } b;
layout(binding = 0) uniform sampler2D t;
layout(location = 0) in vec4 entry;
layout(location = 0) out vec4 result;
void main() {
  vec4 r = texture(t, entry.xy);
  for (int i = 0; i < int(b.v[0].x); ++i) r += b.v[1 + (i & 1)];
  result = r * b.v[3];
}
)";
}  // namespace

struct Compiler::Data {
  struct Task {
    Stage stage;
    std::string glsl;
    Done done;
  };
  Thread thread{};
  std::mutex lock;
  std::condition_variable has_work;
  std::deque<Task> queue;
  bool stop = false;
  uint32_t pending = 0;

  static void Loop(void* self) { static_cast<Data*>(self)->Work(); }

  void Work() {
    const uint64_t t0 = NowNs();
    uam::init(true);
    const uam::Result test = uam::compile(uam::Stage::Fragment, kSelfTest);
    if (test.ok) {
      Reg("[dk] uam ready: self-test compiled in %.1f ms (%zu bytes of DKSH)", (NowNs() - t0) / 1e6,
               test.dksh.size());
    } else {
      Reg("[dk] uam: SELF-TEST FAILED: %s", test.log.c_str());
    }
    FlushReg();
    for (;;) {
      Task task;
      {
        std::unique_lock<std::mutex> latch(lock);
        has_work.wait(latch, [this] { return stop || !queue.empty(); });
        if (stop) {
          break;
        }
        task = std::move(queue.front());
        queue.pop_front();
      }
      const uam::Stage stage = task.stage == Stage::kVertices    ? uam::Stage::Vertex
                               : task.stage == Stage::kGeometry ? uam::Stage::Geometry
                                                                  : uam::Stage::Fragment;
      uam::Result r = uam::compile(stage, task.glsl.c_str());
      task.done(Result{r.ok, std::move(r.dksh), std::move(r.log)});
      std::lock_guard<std::mutex> latch(lock);
      --pending;
    }
    uam::shutdown();
  }
};

Compiler::Compiler() : data_(std::make_unique<Data>()) {
  u64 coreMask = 0;
  int core = -2;
  if (R_SUCCEEDED(svcGetInfo(&coreMask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) && (coreMask & 0x8ull)) {
    core = 3;
  }
  if (R_FAILED(threadCreate(&data_->thread, Data::Loop, data_.get(), nullptr, kStack, kPriority, core)) ||
      R_FAILED(threadStart(&data_->thread))) {
    Fatal("[dk] could not create the shader compiler thread (8 MiB stack, priority 0x%X)", kPriority);
  }
}

Compiler::~Compiler() {
  {
    std::lock_guard<std::mutex> latch(data_->lock);
    data_->stop = true;
  }
  data_->has_work.notify_all();
  threadWaitForExit(&data_->thread);
  threadClose(&data_->thread);
}

void Compiler::Enqueue(bool vertices, std::string glsl, Done done) {
  Enqueue(vertices ? Stage::kVertices : Stage::kFragments, std::move(glsl), std::move(done));
}

void Compiler::Enqueue(Stage stage, std::string glsl, Done done) {
  {
    std::lock_guard<std::mutex> latch(data_->lock);
    data_->queue.push_back({stage, std::move(glsl), std::move(done)});
    ++data_->pending;
  }
  data_->has_work.notify_one();
}

Compiler::Result Compiler::Compile(bool vertices, std::string glsl) {
  return Compile(vertices ? Stage::kVertices : Stage::kFragments, std::move(glsl));
}

Compiler::Result Compiler::Compile(Stage stage, std::string glsl) {
  std::promise<Result> promise;
  std::future<Result> future = promise.get_future();
  Enqueue(stage, std::move(glsl), [&promise](Result r) { promise.set_value(std::move(r)); });
  return future.get();
}

uint32_t Compiler::Pending() const {
  std::lock_guard<std::mutex> latch(data_->lock);
  return data_->pending;
}

}  // namespace rex::deko3d
