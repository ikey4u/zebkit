#include "zebkit/engine/renderer_hooks.h"

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/callback_list.h"
#include "base/command_line.h"
#include "base/functional/bind.h"
#include "base/json/json_writer.h"
#include "base/memory/raw_ptr.h"
#include "base/no_destructor.h"
#include "base/strings/string_util.h"
#include "base/synchronization/lock.h"
#include "base/task/thread_pool.h"
#include "base/task/single_thread_task_runner.h"
#include "base/timer/timer.h"
#include "content/public/browser/render_process_host.h"
#include "content/public/renderer/render_frame.h"
#include "content/public/renderer/render_frame_observer.h"
#include "content/public/renderer/render_thread.h"
#include "content/public/renderer/worker_thread.h"
#include "gin/public/isolate_holder.h"
#include "mojo/public/cpp/bindings/receiver.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "mojo/public/cpp/bindings/self_owned_receiver.h"
#include "services/service_manager/public/cpp/binder_registry.h"
#include "v8/include/v8.h"
#include "zebkit/engine/hook_log.h"
#include "zebkit/engine/renderer_hooks.mojom.h"
#include "zebkit/engine/run_hooks.h"

namespace zebkit {
namespace {
using Event = mojom::ContextEvent;
constexpr size_t kBatch = 32;

using ConfigUpdates = base::RepeatingCallbackList<void(bool)>;
ConfigUpdates& Renderers() {
  static base::NoDestructor<ConfigUpdates> clients;
  return *clients;
}

const char* Topic(Event event) {
  switch (event) {
    case Event::kMainFrame: return "frame.created";
    case Event::kSubframe: return "subframe.created";
    case Event::kWorker: return "worker.created";
    case Event::kWorkerReleased: return "worker.released";
    case Event::kReleased: return "frame.released";
  }
  NOTREACHED();
}

bool IsWorker(Event event) {
  return event == Event::kWorker || event == Event::kWorkerReleased;
}

// V8 termination is thread-safe. Disarm under the same lock as the timeout
// so a delayed task can never interrupt the next observer or a freed isolate.
class Deadline {
 public:
  explicit Deadline(v8::Isolate* isolate) : isolate_(isolate) {}

  void Interrupt() {
    base::AutoLock lock(lock_);
    if (isolate_) {
      expired_ = true;
      isolate_->TerminateExecution();
    }
  }

  bool Disarm() {
    base::AutoLock lock(lock_);
    isolate_ = nullptr;
    return expired_;
  }

 private:
  base::Lock lock_;
  raw_ptr<v8::Isolate> isolate_;
  bool expired_ = false;
};

// Each renderer has a dedicated isolate. No page handles cross this boundary.
class Diagnostics {
 public:
  explicit Diagnostics(const mojom::HookBundle& bundle)
      : isolate_(base::SingleThreadTaskRunner::GetCurrentDefault(),
                 gin::IsolateHolder::kSingleThread, gin::IsolateHolder::IsolateType::kUtility,
                 Params()) {
    auto* isolate = isolate_.isolate();
    v8::Isolate::Scope entered(isolate);
    isolate->SetMicrotasksPolicy(v8::MicrotasksPolicy::kExplicit);
    isolate->AddNearHeapLimitCallback(&HeapLimit, this);
    isolate->AutomaticallyRestoreInitialHeapLimit();
    for (const auto& observer : bundle.observers) {
      auto& slot = slots_.emplace_back();
      slot.workers = observer->include_workers;
      slot.error = Run(base::Milliseconds(500), [&] {
        return Load(slot, observer->source);
      });
      if (slot.error.empty())
        ++loaded_;
      else
        slot.Disable();
    }
  }

  uint32_t loaded() const { return loaded_; }

  void Sample(mojom::ContextRecord& record) {
    auto* isolate = isolate_.isolate();
    v8::Isolate::Scope entered(isolate);
    v8::HandleScope handles(isolate);
    v8::Local<v8::Value> args[] = {
        v8::String::NewFromUtf8(isolate, Topic(record.event)).ToLocalChecked(),
        v8::Integer::New(isolate, record.id)};
    for (uint32_t i = 0; i < slots_.size(); ++i) {
      auto& slot = slots_[i];
      if (IsWorker(record.event) && !slot.workers)
        continue;
      if (!slot.callback.IsEmpty()) {
        std::optional<int32_t> value;
        slot.error = Run(base::Milliseconds(100), [&]() -> std::string {
          auto context = slot.context.Get(isolate);
          v8::Context::Scope scope(context);
          v8::Local<v8::Value> result;
          if (!slot.callback.Get(isolate)->Call(context, v8::Undefined(isolate), 2, args)
                   .ToLocal(&result))
            return "onContext failed";
          if (result->IsInt32())
            value = result.As<v8::Int32>()->Value();
          return {};
        });
        if (!slot.error.empty())
          slot.Disable();
        else if (value)
          record.samples.push_back(mojom::Sample::New(i, *value, std::string()));
      }
      if (!slot.error.empty())
        record.samples.push_back(mojom::Sample::New(i, 0, std::exchange(slot.error, {})));
    }
  }

 private:
  struct Slot {
    void Disable() {
      callback.Reset();
      context.Reset();
    }

    bool workers = false;
    std::string error;
    v8::Global<v8::Context> context;
    v8::Global<v8::Function> callback;
  };

  static std::unique_ptr<v8::Isolate::CreateParams> Params() {
    auto params = gin::IsolateHolder::getDefaultIsolateParams();
    params->constraints.ConfigureDefaultsFromHeapSize(0, 64 * 1024 * 1024);
    params->allow_atomics_wait = false;
    return params;
  }

  static size_t HeapLimit(void* data, size_t current, size_t initial) {
    auto* self = static_cast<Diagnostics*>(data);
    self->exhausted_ = true;
    self->isolate_.isolate()->TerminateExecution();
    // Let V8 finish unwinding rather than immediately aborting on OOM.
    return current + 8 * 1024 * 1024;
  }

  template <typename Function>
  std::string Run(base::TimeDelta timeout, Function run) {
    if (exhausted_)
      return "diagnostic heap limit exceeded";
    auto* isolate = isolate_.isolate();
    v8::HandleScope handles(isolate);
    v8::TryCatch errors(isolate);
    auto deadline = std::make_shared<Deadline>(isolate);
    if (!base::ThreadPool::PostDelayedTask(
            FROM_HERE, {base::TaskPriority::USER_BLOCKING},
            base::BindOnce(&Deadline::Interrupt, deadline), timeout))
      return "cannot schedule diagnostic timeout";
    std::string error = run();
    if (deadline->Disarm() || exhausted_ || errors.HasTerminated()) {
      isolate->CancelTerminateExecution();
      return exhausted_ ? "diagnostic heap limit exceeded" : "diagnostic execution timed out";
    }
    if (errors.HasCaught() && !errors.Message().IsEmpty()) {
      v8::String::Utf8Value message(isolate, errors.Message()->Get());
      if (*message)
        return std::string(base::TruncateUTF8ToByteSize(*message, 256));
    }
    return error;
  }

  std::string Load(Slot& slot, const std::string& source) {
    auto* isolate = isolate_.isolate();
    auto context = v8::Context::New(isolate);
    v8::Context::Scope scope(context);
    v8::ScriptOrigin origin(v8::String::NewFromUtf8Literal(isolate, "diagnostics.mjs"),
                            0, 0, false, -1, {}, false, false, true);
    auto code = v8::String::NewFromUtf8(isolate, source.c_str()).ToLocalChecked();
    v8::ScriptCompiler::Source input(code, origin);
    v8::Local<v8::Module> module;
    if (!v8::ScriptCompiler::CompileModule(isolate, &input).ToLocal(&module))
      return "compilation failed";
    if (module->GetModuleRequests()->Length())
      return "imports are unsupported";
    if (!module->InstantiateModule(context, static_cast<v8::Module::ResolveModuleCallback>(nullptr))
             .FromMaybe(false))
      return "instantiation failed";
    if (module->IsGraphAsync())
      return "top-level await is unsupported";
    v8::Local<v8::Promise> result;
    if (!module->Evaluate(context).ToLocal(&result))
      return "module evaluation failed";
    if (result->State() == v8::Promise::kRejected) {
      isolate->ThrowException(result->Result());
      return "module rejected";
    }
    if (result->State() != v8::Promise::kFulfilled)
      return "asynchronous evaluation is unsupported";
    v8::Local<v8::Value> function;
    if (!module->GetModuleNamespace().As<v8::Object>()->Get(
            context, v8::String::NewFromUtf8Literal(isolate, "onContext")).ToLocal(&function) ||
        !function->IsFunction())
      return "expected onContext export";
    slot.context.Reset(isolate, context);
    slot.callback.Reset(isolate, function.As<v8::Function>());
    return {};
  }

  bool exhausted_ = false;
  gin::IsolateHolder isolate_;
  std::vector<Slot> slots_;
  uint32_t loaded_ = 0;
};

class Host final : public mojom::HookHost {
 public:
  explicit Host(content::ChildProcessId process) : process_(process) {}

  void Subscribe(mojo::PendingRemote<mojom::RendererHooks> client) override {
    if (remote_ || !LiveHookLog())
      return;
    remote_.Bind(std::move(client));
    updates_ = Renderers().Add(base::BindRepeating(&Host::Configure, base::Unretained(this)));
    Configure(false);
  }

  // A renderer flushes its previous batch before Applied on the same pipe.
  // Keep both name tables until that boundary. Coalesce rapid updates while
  // a snapshot is in flight, so a stalled renderer cannot retain old sources.
  void Configure(bool stop) {
    if (stop) {
      remote_.reset();
      updates_ = {};
      return;
    }
    if (pending_ || applied_ == HookVersion())
      return;
    auto snapshot = mojom::HookBundle::New();
    snapshot->version = pending_ = HookVersion();
    snapshot->contexts = true;
    for (const auto& observer : RendererObservers()) {
      next_.push_back({observer.name, observer.workers});
      snapshot->observers.push_back(
          mojom::ObserverModule::New(observer.name, observer.source, observer.workers));
    }
    remote_->Configure(std::move(snapshot));
  }

  void Applied(int32_t version, uint32_t loaded, uint32_t failed) override {
    auto* process = content::RenderProcessHost::FromID(process_);
    if (!remote_ || version <= 0 || version != pending_ ||
        !process || !process->GetProcess().IsValid() ||
        loaded > next_.size() || failed != next_.size() - loaded)
      return;
    applied_ = std::exchange(pending_, 0);
    observers_ = std::exchange(next_, {});
    HookConfigLog(static_cast<int>(process->GetProcess().Pid()), version, loaded, failed);
    Configure(false);
  }

  void Report(int32_t version, std::vector<mojom::ContextRecordPtr> records,
              uint32_t dropped) override {
    auto* process = content::RenderProcessHost::FromID(process_);
    if (!process || !process->GetProcess().IsValid() || records.size() > kBatch ||
        !remote_ || version <= 0 || version != applied_)
      return;
    const int pid = static_cast<int>(process->GetProcess().Pid());
    if (dropped)
      HookContextLog(pid, version, "renderer.dropped", dropped, false);
    for (const auto& record : records) {
      const char* topic = Topic(record->event);
      HookContextLog(pid, version, topic, record->id, IsWorker(record->event));
      NativeEvent(topic, pid, record->id, version);
      if (record->samples.size() > observers_.size())
        continue;
      for (const auto& sample : record->samples) {
        if (sample->observer >= observers_.size() || sample->error.size() > 256)
          continue;
        const auto& observer = observers_[sample->observer];
        if (IsWorker(record->event) && !observer.workers)
          continue;
        HookSampleLog(pid, version, topic, record->id, IsWorker(record->event),
                      observer.name, sample->value, sample->error);
      }
    }
  }

 private:
  const content::ChildProcessId process_;
  struct ObserverInfo {
    std::string name;
    bool workers;
  };
  mojo::Remote<mojom::RendererHooks> remote_;
  std::vector<ObserverInfo> observers_;
  std::vector<ObserverInfo> next_;
  int32_t pending_ = 0;
  base::CallbackListSubscription updates_;
  int32_t applied_ = 0;
};

class Client final : public mojom::RendererHooks {
 public:
  Client() : runner_(base::SingleThreadTaskRunner::GetCurrentDefault()) {
    content::RenderThread::Get()->BindHostReceiver(host_.BindNewPipeAndPassReceiver());
    host_->Subscribe(receiver_.BindNewPipeAndPassRemote());
  }

  void Configure(mojom::HookBundlePtr bundle) override {
    if (bundle->version <= version_)
      return;
    if (version_)
      Flush();
    version_ = bundle->version;
    enabled_ = bundle->contexts;
    diagnostics_.reset();
    if (!bundle->observers.empty())
      diagnostics_ = std::make_unique<Diagnostics>(*bundle);
    const uint32_t loaded = diagnostics_ ? diagnostics_->loaded() : 0;
    host_->Applied(version_, loaded, bundle->observers.size() - loaded);
    Flush();
  }

  void Worker(Event event, int id) {
    runner_->PostTask(FROM_HERE, base::BindOnce(&Client::Record, base::Unretained(this),
                                                event, id));
  }

  void Record(Event event, int id) {
    if (!enabled_)
      return;
    if (records_.size() == kBatch) {
      ++dropped_;
      return;
    }
    auto record = mojom::ContextRecord::New();
    record->event = event;
    record->id = id;
    records_.push_back(std::move(record));
    if (!version_)
      return;  // Buffer initial contexts until the browser's first snapshot.
    if (records_.size() == kBatch || event == Event::kReleased ||
        event == Event::kWorkerReleased)
      Flush();
    else if (!timer_.IsRunning())
      timer_.Start(FROM_HERE, base::Milliseconds(20), this, &Client::Flush);
  }

 private:
  void Flush() {
    timer_.Stop();
    if (diagnostics_) {
      for (auto& record : records_)
        diagnostics_->Sample(*record);
    }
    if (!records_.empty())
      host_->Report(version_, std::exchange(records_, {}), std::exchange(dropped_, 0));
  }

  const scoped_refptr<base::SingleThreadTaskRunner> runner_;
  mojo::Remote<mojom::HookHost> host_;
  mojo::Receiver<mojom::RendererHooks> receiver_{this};
  std::unique_ptr<Diagnostics> diagnostics_;
  base::OneShotTimer timer_;
  std::vector<mojom::ContextRecordPtr> records_;
  int32_t version_ = 0;
  uint32_t dropped_ = 0;
  bool enabled_ = true;
};

// Process lifetime. Worker threads only post to the renderer main thread.
std::atomic<Client*> client{nullptr};

// Chromium maintains a separate observer list for each worker thread.
thread_local bool observing_worker = false;
class WorkerObserver final : public content::WorkerThread::Observer {
 public:
  void WillStopCurrentWorkerThread() override {
    observing_worker = false;
    client.load()->Worker(Event::kWorkerReleased, content::WorkerThread::GetCurrentId());
  }
};

class Frame final : public content::RenderFrameObserver {
 public:
  explicit Frame(content::RenderFrame* frame) : RenderFrameObserver(frame) {}
  void OnDestruct() override {
    for (const auto& item : contexts_) {
      if (!item.context.IsEmpty())
        client.load()->Record(Event::kReleased, item.id);
    }
    delete this;
  }

  void DidCreateScriptContext(v8::Local<v8::Context> context, int32_t world) override {
    if (world != 0)
      return;
    std::erase_if(contexts_, [](const Context& item) { return item.context.IsEmpty(); });
    static int next = 0;
    const int id = ++next;
    contexts_.push_back({v8::Global<v8::Context>(v8::Isolate::GetCurrent(), context), id});
    contexts_.back().context.SetWeak();
    client.load()->Record(render_frame()->IsMainFrame() ? Event::kMainFrame : Event::kSubframe, id);
  }
  void WillReleaseScriptContext(v8::Local<v8::Context> context, int32_t world) override {
    if (world != 0)
      return;
    for (auto it = contexts_.begin(); it != contexts_.end(); ++it) {
      if (!it->context.IsEmpty() && it->context == context) {
        client.load()->Record(Event::kReleased, it->id);
        contexts_.erase(it);
        return;
      }
    }
  }

 private:
  struct Context {
    v8::Global<v8::Context> context;
    int id;
  };
  std::vector<Context> contexts_;
};
}  // namespace

void RegisterHookHost(service_manager::BinderRegistry* registry, content::RenderProcessHost* process) {
  if (!LiveHookLog())
    return;
  registry->AddInterface(base::BindRepeating(
      [](content::ChildProcessId id, mojo::PendingReceiver<mojom::HookHost> receiver) {
        mojo::MakeSelfOwnedReceiver(std::make_unique<Host>(id), std::move(receiver));
      }, process->GetID()), base::SingleThreadTaskRunner::GetCurrentDefault());
}

void StopRendererHooks() {
  Renderers().Notify(true);
}

void BroadcastHookVersion() {
  Renderers().Notify(false);
}

void StartRendererHooks() {
  if (!base::CommandLine::ForCurrentProcess()->HasSwitch("zebkit-log-contexts"))
    return;
  static base::NoDestructor<Client> instance;
  client.store(instance.get());
}

void ObserveHookContexts(content::RenderFrame* frame) {
  if (client.load())
    new Frame(frame);
}

void ObserveHookWorker() {
  auto* renderer = client.load();
  if (!renderer)
    return;
  const int id = content::WorkerThread::GetCurrentId();
  if (id <= 0 || observing_worker)
    return;
  observing_worker = true;
  static base::NoDestructor<WorkerObserver> observer;
  content::WorkerThread::AddObserver(observer.get());
  renderer->Worker(Event::kWorker, id);
}
}  // namespace zebkit
