// window.chrome in pages, as Chrome's renderer makes it: chrome.loadTimes()
// and chrome.csi(), the timing of the page's load, by Chrome's own code
// (chrome/renderer/loadtimes_bindings.cc, built here as it is). Sites read
// window.chrome to know that they run in Chrome; content has none.
// The legacy chrome.app queries report that no hosted app is installed;
// these queries need no extension runtime. The contract is in
// chrome/common/extensions/api/app.json and
// chrome/renderer/extensions/api/app_hooks_delegate.cc.

#include <initializer_list>
#include <string>
#include <utility>

#include "base/command_line.h"
#include "base/functional/bind.h"
#include "base/task/single_thread_task_runner.h"
#include "chrome/renderer/loadtimes_bindings.h"
#include "content/public/renderer/chrome_object_extensions_utils.h"
#include "content/public/renderer/render_frame.h"
#include "content/public/renderer/render_frame_observer.h"
#include "gin/converter.h"
#include "third_party/blink/public/web/web_local_frame.h"
#include "v8/include/v8-container.h"
#include "v8/include/v8-context.h"
#include "v8/include/v8-exception.h"
#include "v8/include/v8-function.h"
#include "v8/include/v8-microtask-queue.h"
#include "v8/include/v8-persistent-handle.h"
#include "v8/include/v8-promise.h"
#include "v8/include/v8-template.h"
#include "zebkit/engine/engine.h"

namespace zebkit {

namespace {

// Chromium exposes these hosted-app queries to ordinary pages. Zebkit has
// no hosted-app registry, so the actual states are not installed / cannot run.
bool CheckNoArguments(const v8::FunctionCallbackInfo<v8::Value>& info) {
  if (info.Length() == 0)
    return true;
  info.GetIsolate()->ThrowException(v8::Exception::TypeError(
      gin::StringToV8(info.GetIsolate(), "No matching chrome.app signature")));
  return false;
}

void NotInstalled(const v8::FunctionCallbackInfo<v8::Value>& info) {
  if (CheckNoArguments(info))
    info.GetReturnValue().Set(false);
}

void NoDetails(const v8::FunctionCallbackInfo<v8::Value>& info) {
  if (CheckNoArguments(info))
    info.GetReturnValue().Set(v8::Null(info.GetIsolate()));
}

void CannotRun(const v8::FunctionCallbackInfo<v8::Value>& info) {
  if (CheckNoArguments(info))
    info.GetReturnValue().Set(gin::StringToV8(info.GetIsolate(), "cannot_run"));
}

void IsInstalled(v8::Local<v8::Name>,
                 const v8::PropertyCallbackInfo<v8::Value>& info) {
  info.GetReturnValue().Set(false);
}

void IgnoreInstallAssignment(v8::Local<v8::Name>, v8::Local<v8::Value>,
                             const v8::PropertyCallbackInfo<v8::Boolean>&) {}

void InstallState(const v8::FunctionCallbackInfo<v8::Value>& info) {
  auto* isolate = info.GetIsolate();
  if (info.Length() != 1 || !info[0]->IsFunction()) {
    isolate->ThrowException(v8::Exception::TypeError(
        gin::StringToV8(isolate, "chrome.app.installState requires a callback")));
    return;
  }
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE,
      base::BindOnce(
          [](v8::Isolate* isolate, v8::Global<v8::Context> saved_context,
             v8::Global<v8::Function> saved_callback) {
            v8::HandleScope handles(isolate);
            auto context = saved_context.Get(isolate);
            auto* frame = blink::WebLocalFrame::FrameForContext(context);
            // Navigation/removal must not run a callback in an old document.
            if (!frame || frame->MainWorldScriptContext() != context)
              return;
            v8::Context::Scope scope(context);
            v8::Local<v8::Value> args[] = {
                gin::StringToV8(isolate, "not_installed")};
            // Blink checks script execution policy, runs microtasks and
            // reports callback exceptions to the page as other async APIs do.
            (void)frame->ExecuteMethodAndReturnValue(
                saved_callback.Get(isolate), context->Global(), 1, args);
          },
          isolate, v8::Global<v8::Context>(isolate, isolate->GetCurrentContext()),
          v8::Global<v8::Function>(isolate, info[0].As<v8::Function>())));
}

void InstallLegacyApp(v8::Local<v8::Context> context) {
  auto* isolate = v8::Isolate::GetCurrent();
  v8::MicrotasksScope microtasks(isolate, context->GetMicrotaskQueue(),
                               v8::MicrotasksScope::kDoNotRunMicrotasks);
  v8::Context::Scope scope(context);
  auto app_template = v8::ObjectTemplate::New(isolate);
  app_template->SetNativeDataProperty(gin::StringToSymbol(isolate, "isInstalled"),
                                     IsInstalled, IgnoreInstallAssignment);
  auto app = app_template->NewInstance(context).ToLocalChecked();
  const struct {
    const char* name;
    v8::FunctionCallback callback;
  } methods[] = {{"getIsInstalled", NotInstalled}, {"getDetails", NoDetails},
                 {"runningState", CannotRun}, {"installState", InstallState}};
  for (auto method : methods) {
    app->Set(context, gin::StringToV8(isolate, method.name),
             v8::Function::New(context, method.callback).ToLocalChecked())
        .Check();
  }
  auto install_states = v8::Object::New(isolate);
  install_states
      ->Set(context, gin::StringToV8(isolate, "NOT_INSTALLED"),
            gin::StringToV8(isolate, "not_installed"))
      .Check();
  install_states
      ->Set(context, gin::StringToV8(isolate, "INSTALLED"),
            gin::StringToV8(isolate, "installed"))
      .Check();
  install_states
      ->Set(context, gin::StringToV8(isolate, "DISABLED"),
            gin::StringToV8(isolate, "disabled"))
      .Check();
  app->Set(context, gin::StringToV8(isolate, "InstallState"), install_states)
      .Check();
  auto running_states = v8::Object::New(isolate);
  running_states
      ->Set(context, gin::StringToV8(isolate, "RUNNING"),
            gin::StringToV8(isolate, "running"))
      .Check();
  running_states
      ->Set(context, gin::StringToV8(isolate, "CANNOT_RUN"),
            gin::StringToV8(isolate, "cannot_run"))
      .Check();
  running_states
      ->Set(context, gin::StringToV8(isolate, "READY_TO_RUN"),
            gin::StringToV8(isolate, "ready_to_run"))
      .Check();
  app->Set(context, gin::StringToV8(isolate, "RunningState"), running_states)
      .Check();
  content::GetOrCreateChromeObject(isolate, context)
      ->Set(context, gin::StringToV8(isolate, "app"), app)
      .Check();
}

// Minimal chrome.runtime surface exposed to ordinary web pages in Chrome
// (extensions/common/api/runtime.json and _api_features.json: connect,
// sendMessage, lastError and the standard enums; id is undefined outside an
// extension). Zebkit has no extensions installed, so messaging reports no
// receiving extension asynchronously, as Chrome does for an unknown ID.
constexpr char kNoReceiverMessage[] =
    "Could not establish connection. Receiving end does not exist.";

v8::Local<v8::Private> RuntimePrivateKey(v8::Isolate* isolate,
                                         const char* name) {
  return v8::Private::ForApi(isolate, gin::StringToV8(isolate, name));
}

void GetRuntimeLastError(v8::Local<v8::Name>,
                         const v8::PropertyCallbackInfo<v8::Value>& info) {
  auto* isolate = info.GetIsolate();
  auto context = isolate->GetCurrentContext();
  auto key = RuntimePrivateKey(isolate, "zebkit.chrome.runtime.lastError");
  v8::Local<v8::Value> value;
  if (info.Holder()->GetPrivate(context, key).ToLocal(&value) &&
      !value.IsEmpty()) {
    info.GetReturnValue().Set(value);
  } else {
    info.GetReturnValue().SetUndefined();
  }
}

void SetRuntimeLastError(v8::Isolate* isolate,
                         v8::Local<v8::Context> context,
                         v8::Local<v8::Object> runtime,
                         const char* message) {
  auto key = RuntimePrivateKey(isolate, "zebkit.chrome.runtime.lastError");
  if (!message) {
    runtime->SetPrivate(context, key, v8::Undefined(isolate)).Check();
    return;
  }
  auto err = v8::Object::New(isolate);
  err->Set(context, gin::StringToV8(isolate, "message"),
           gin::StringToV8(isolate, message))
      .Check();
  runtime->SetPrivate(context, key, err).Check();
}

v8::Local<v8::Array> EventListeners(v8::Isolate* isolate,
                                    v8::Local<v8::Context> context,
                                    v8::Local<v8::Object> event_obj) {
  auto key = RuntimePrivateKey(isolate, "zebkit.chrome.runtime.listeners");
  v8::Local<v8::Value> value;
  if (event_obj->GetPrivate(context, key).ToLocal(&value) && value->IsArray())
    return value.As<v8::Array>();
  auto empty = v8::Array::New(isolate, 0);
  event_obj->SetPrivate(context, key, empty).Check();
  return empty;
}

void EventAddListener(const v8::FunctionCallbackInfo<v8::Value>& info) {
  auto* isolate = info.GetIsolate();
  if (info.Length() < 1 || !info[0]->IsFunction()) {
    isolate->ThrowException(v8::Exception::TypeError(
        gin::StringToV8(isolate, "Event listener must be a function")));
    return;
  }
  auto context = isolate->GetCurrentContext();
  auto listeners = EventListeners(isolate, context, info.This());
  const uint32_t len = listeners->Length();
  for (uint32_t i = 0; i < len; ++i) {
    v8::Local<v8::Value> item;
    if (listeners->Get(context, i).ToLocal(&item) && item->StrictEquals(info[0]))
      return;
  }
  listeners->Set(context, len, info[0]).Check();
}

void EventRemoveListener(const v8::FunctionCallbackInfo<v8::Value>& info) {
  auto* isolate = info.GetIsolate();
  if (info.Length() < 1 || !info[0]->IsFunction()) {
    isolate->ThrowException(v8::Exception::TypeError(
        gin::StringToV8(isolate, "Event listener must be a function")));
    return;
  }
  auto context = isolate->GetCurrentContext();
  auto listeners = EventListeners(isolate, context, info.This());
  auto next = v8::Array::New(isolate, 0);
  uint32_t out = 0;
  const uint32_t len = listeners->Length();
  for (uint32_t i = 0; i < len; ++i) {
    v8::Local<v8::Value> item;
    if (listeners->Get(context, i).ToLocal(&item) && !item->StrictEquals(info[0]))
      next->Set(context, out++, item).Check();
  }
  auto key = RuntimePrivateKey(isolate, "zebkit.chrome.runtime.listeners");
  info.This()->SetPrivate(context, key, next).Check();
}

void EventHasListener(const v8::FunctionCallbackInfo<v8::Value>& info) {
  auto* isolate = info.GetIsolate();
  if (info.Length() < 1 || !info[0]->IsFunction()) {
    isolate->ThrowException(v8::Exception::TypeError(
        gin::StringToV8(isolate, "Event listener must be a function")));
    return;
  }
  auto context = isolate->GetCurrentContext();
  auto listeners = EventListeners(isolate, context, info.This());
  const uint32_t len = listeners->Length();
  for (uint32_t i = 0; i < len; ++i) {
    v8::Local<v8::Value> item;
    if (listeners->Get(context, i).ToLocal(&item) && item->StrictEquals(info[0])) {
      info.GetReturnValue().Set(true);
      return;
    }
  }
  info.GetReturnValue().Set(false);
}

void EventHasListeners(const v8::FunctionCallbackInfo<v8::Value>& info) {
  auto* isolate = info.GetIsolate();
  auto context = isolate->GetCurrentContext();
  auto listeners = EventListeners(isolate, context, info.This());
  info.GetReturnValue().Set(listeners->Length() > 0);
}

v8::Local<v8::Function> NamedFunction(v8::Isolate* isolate,
                                      v8::Local<v8::Context> context,
                                      const char* name,
                                      v8::FunctionCallback callback) {
  auto fn = v8::Function::New(context, callback).ToLocalChecked();
  fn->SetName(gin::StringToV8(isolate, name));
  return fn;
}

v8::Local<v8::Object> MakeEvent(v8::Isolate* isolate,
                                v8::Local<v8::Context> context) {
  auto event_obj = v8::Object::New(isolate);
  auto key = RuntimePrivateKey(isolate, "zebkit.chrome.runtime.listeners");
  event_obj->SetPrivate(context, key, v8::Array::New(isolate, 0)).Check();
  const struct {
    const char* name;
    v8::FunctionCallback callback;
  } methods[] = {
      {"addListener", EventAddListener},
      {"removeListener", EventRemoveListener},
      {"hasListener", EventHasListener},
      {"hasListeners", EventHasListeners},
  };
  for (auto method : methods) {
    event_obj
        ->Set(context, gin::StringToV8(isolate, method.name),
              NamedFunction(isolate, context, method.name, method.callback))
        .Check();
  }
  return event_obj;
}

void PortDisconnect(const v8::FunctionCallbackInfo<v8::Value>& info) {
  auto* isolate = info.GetIsolate();
  auto context = isolate->GetCurrentContext();
  auto key = RuntimePrivateKey(isolate, "zebkit.chrome.runtime.disconnected");
  info.This()->SetPrivate(context, key, v8::Boolean::New(isolate, true)).Check();
}

void PortPostMessage(const v8::FunctionCallbackInfo<v8::Value>& info) {
  auto* isolate = info.GetIsolate();
  auto context = isolate->GetCurrentContext();
  auto key = RuntimePrivateKey(isolate, "zebkit.chrome.runtime.disconnected");
  v8::Local<v8::Value> disconnected;
  if (info.This()->GetPrivate(context, key).ToLocal(&disconnected) &&
      disconnected->IsTrue()) {
    isolate->ThrowException(v8::Exception::Error(
        gin::StringToV8(isolate, "Attempting to use a disconnected port object")));
  }
}

void RuntimeConnect(const v8::FunctionCallbackInfo<v8::Value>& info) {
  auto* isolate = info.GetIsolate();
  auto context = isolate->GetCurrentContext();
  if (info.Length() < 1 || info.Length() > 2 || !info[0]->IsString()) {
    isolate->ThrowException(v8::Exception::TypeError(gin::StringToV8(
        isolate,
        "Error in invocation of runtime.connect(optional string extensionId, "
        "optional object connectInfo): chrome.runtime.connect() called from a "
        "webpage must specify an Extension ID (string) for its first "
        "argument.")));
    return;
  }
  std::string name;
  if (info.Length() == 2 && !info[1]->IsUndefined() && !info[1]->IsNull()) {
    if (!info[1]->IsObject() || info[1]->IsArray() || info[1]->IsFunction()) {
      isolate->ThrowException(v8::Exception::TypeError(gin::StringToV8(
          isolate,
          "Error in invocation of runtime.connect(optional string extensionId, "
          "optional object connectInfo): Invalid type for connectInfo.")));
      return;
    }
    v8::Local<v8::Value> name_value;
    if (info[1].As<v8::Object>()
            ->Get(context, gin::StringToV8(isolate, "name"))
            .ToLocal(&name_value) &&
        name_value->IsString()) {
      gin::ConvertFromV8(isolate, name_value, &name);
    }
  }
  auto port = v8::Object::New(isolate);
  auto disconnected_key =
      RuntimePrivateKey(isolate, "zebkit.chrome.runtime.disconnected");
  port->SetPrivate(context, disconnected_key, v8::Boolean::New(isolate, false))
      .Check();
  port->Set(context, gin::StringToV8(isolate, "name"),
            gin::StringToV8(isolate, name))
      .Check();
  port->Set(context, gin::StringToV8(isolate, "disconnect"),
            NamedFunction(isolate, context, "disconnect", PortDisconnect))
      .Check();
  port->Set(context, gin::StringToV8(isolate, "postMessage"),
            NamedFunction(isolate, context, "postMessage", PortPostMessage))
      .Check();
  auto on_disconnect = MakeEvent(isolate, context);
  auto on_message = MakeEvent(isolate, context);
  port->Set(context, gin::StringToV8(isolate, "onDisconnect"), on_disconnect)
      .Check();
  port->Set(context, gin::StringToV8(isolate, "onMessage"), on_message).Check();

  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE,
      base::BindOnce(
          [](v8::Isolate* isolate, v8::Global<v8::Context> saved_context,
             v8::Global<v8::Object> saved_runtime,
             v8::Global<v8::Object> saved_port,
             v8::Global<v8::Object> saved_event) {
            v8::HandleScope handles(isolate);
            auto context = saved_context.Get(isolate);
            auto* frame = blink::WebLocalFrame::FrameForContext(context);
            if (!frame || frame->MainWorldScriptContext() != context)
              return;
            v8::Context::Scope scope(context);
            auto port = saved_port.Get(isolate);
            auto disconnected_key = RuntimePrivateKey(
                isolate, "zebkit.chrome.runtime.disconnected");
            v8::Local<v8::Value> already;
            if (port->GetPrivate(context, disconnected_key).ToLocal(&already) &&
                already->IsTrue()) {
              return;
            }
            port->SetPrivate(context, disconnected_key,
                             v8::Boolean::New(isolate, true))
                .Check();
            auto runtime = saved_runtime.Get(isolate);
            auto listeners =
                EventListeners(isolate, context, saved_event.Get(isolate));
            const uint32_t len = listeners->Length();
            if (len == 0)
              return;
            {
              v8::MicrotasksScope microtasks(
                  isolate, context->GetMicrotaskQueue(),
                  v8::MicrotasksScope::kDoNotRunMicrotasks);
              SetRuntimeLastError(isolate, context, runtime, kNoReceiverMessage);
              v8::Local<v8::Value> args[] = {port};
              for (uint32_t i = 0; i < len; ++i) {
                v8::Local<v8::Value> listener;
                if (listeners->Get(context, i).ToLocal(&listener) &&
                    listener->IsFunction()) {
                  (void)frame->ExecuteMethodAndReturnValue(
                      listener.As<v8::Function>(), context->Global(), 1, args);
                }
              }
              SetRuntimeLastError(isolate, context, runtime, nullptr);
            }
            context->GetMicrotaskQueue()->PerformCheckpoint(isolate);
          },
          isolate, v8::Global<v8::Context>(isolate, context),
          v8::Global<v8::Object>(isolate, info.This()),
          v8::Global<v8::Object>(isolate, port),
          v8::Global<v8::Object>(isolate, on_disconnect)));
  info.GetReturnValue().Set(port);
}

void RuntimeSendMessage(const v8::FunctionCallbackInfo<v8::Value>& info) {
  auto* isolate = info.GetIsolate();
  auto context = isolate->GetCurrentContext();
  if (info.Length() < 2 || info.Length() > 4 || !info[0]->IsString()) {
    isolate->ThrowException(v8::Exception::TypeError(gin::StringToV8(
        isolate,
        "Error in invocation of runtime.sendMessage(optional string "
        "extensionId, any message, optional object options, optional function "
        "callback): chrome.runtime.sendMessage() called from a webpage must "
        "specify an Extension ID (string) for its first argument.")));
    return;
  }
  v8::Local<v8::Function> callback;
  if (info.Length() == 3) {
    if (info[2]->IsFunction()) {
      callback = info[2].As<v8::Function>();
    } else if (!info[2]->IsUndefined() && !info[2]->IsNull() &&
               (!info[2]->IsObject() || info[2]->IsArray())) {
      isolate->ThrowException(v8::Exception::TypeError(gin::StringToV8(
          isolate,
          "Error in invocation of runtime.sendMessage: Invalid options.")));
      return;
    }
  } else if (info.Length() == 4) {
    if (!info[2]->IsUndefined() && !info[2]->IsNull() &&
        (!info[2]->IsObject() || info[2]->IsArray() || info[2]->IsFunction())) {
      isolate->ThrowException(v8::Exception::TypeError(gin::StringToV8(
          isolate,
          "Error in invocation of runtime.sendMessage: Invalid options.")));
      return;
    }
    if (info[3]->IsFunction()) {
      callback = info[3].As<v8::Function>();
    } else if (!info[3]->IsUndefined() && !info[3]->IsNull()) {
      isolate->ThrowException(v8::Exception::TypeError(gin::StringToV8(
          isolate,
          "Error in invocation of runtime.sendMessage: Invalid callback.")));
      return;
    }
  }
  if (!callback.IsEmpty()) {
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](v8::Isolate* isolate, v8::Global<v8::Context> saved_context,
               v8::Global<v8::Object> saved_runtime,
               v8::Global<v8::Function> saved_callback) {
              v8::HandleScope handles(isolate);
              auto context = saved_context.Get(isolate);
              auto* frame = blink::WebLocalFrame::FrameForContext(context);
              if (!frame || frame->MainWorldScriptContext() != context)
                return;
              v8::Context::Scope scope(context);
              auto runtime = saved_runtime.Get(isolate);
              {
                v8::MicrotasksScope microtasks(
                    isolate, context->GetMicrotaskQueue(),
                    v8::MicrotasksScope::kDoNotRunMicrotasks);
                SetRuntimeLastError(isolate, context, runtime,
                                    kNoReceiverMessage);
                (void)frame->ExecuteMethodAndReturnValue(
                    saved_callback.Get(isolate), context->Global(), 0, nullptr);
                SetRuntimeLastError(isolate, context, runtime, nullptr);
              }
              context->GetMicrotaskQueue()->PerformCheckpoint(isolate);
            },
            isolate, v8::Global<v8::Context>(isolate, context),
            v8::Global<v8::Object>(isolate, info.This()),
            v8::Global<v8::Function>(isolate, callback)));
    return;
  }
  auto resolver = v8::Promise::Resolver::New(context).ToLocalChecked();
  resolver
      ->Reject(context, v8::Exception::Error(
                            gin::StringToV8(isolate, kNoReceiverMessage)))
      .Check();
  info.GetReturnValue().Set(resolver->GetPromise());
}

void SetRuntimeEnum(v8::Isolate* isolate,
                    v8::Local<v8::Context> context,
                    v8::Local<v8::Object> runtime,
                    const char* name,
                    std::initializer_list<std::pair<const char*, const char*>>
                        entries) {
  auto obj = v8::Object::New(isolate);
  for (auto [key, value] : entries) {
    obj->Set(context, gin::StringToV8(isolate, key),
             gin::StringToV8(isolate, value))
        .Check();
  }
  runtime->Set(context, gin::StringToV8(isolate, name), obj).Check();
}

void InstallRuntime(v8::Local<v8::Context> context) {
  auto* isolate = v8::Isolate::GetCurrent();
  v8::MicrotasksScope microtasks(isolate, context->GetMicrotaskQueue(),
                                 v8::MicrotasksScope::kDoNotRunMicrotasks);
  v8::Context::Scope scope(context);
  auto runtime_template = v8::ObjectTemplate::New(isolate);
  runtime_template->SetNativeDataProperty(
      gin::StringToSymbol(isolate, "lastError"), GetRuntimeLastError);
  auto runtime = runtime_template->NewInstance(context).ToLocalChecked();
  SetRuntimeLastError(isolate, context, runtime, nullptr);
  runtime
      ->Set(context, gin::StringToV8(isolate, "id"), v8::Undefined(isolate))
      .Check();
  runtime
      ->Set(context, gin::StringToV8(isolate, "connect"),
            NamedFunction(isolate, context, "connect", RuntimeConnect))
      .Check();
  runtime
      ->Set(context, gin::StringToV8(isolate, "sendMessage"),
            NamedFunction(isolate, context, "sendMessage", RuntimeSendMessage))
      .Check();
  SetRuntimeEnum(isolate, context, runtime, "OnInstalledReason",
                 {{"CHROME_UPDATE", "chrome_update"},
                  {"INSTALL", "install"},
                  {"SHARED_MODULE_UPDATE", "shared_module_update"},
                  {"UPDATE", "update"}});
  SetRuntimeEnum(isolate, context, runtime, "OnRestartRequiredReason",
                 {{"APP_UPDATE", "app_update"},
                  {"OS_UPDATE", "os_update"},
                  {"PERIODIC", "periodic"}});
  SetRuntimeEnum(isolate, context, runtime, "PlatformArch",
                 {{"ARM", "arm"},
                  {"ARM64", "arm64"},
                  {"MIPS", "mips"},
                  {"MIPS64", "mips64"},
                  {"RISCV64", "riscv64"},
                  {"X86_32", "x86-32"},
                  {"X86_64", "x86-64"}});
  SetRuntimeEnum(isolate, context, runtime, "PlatformNaclArch",
                 {{"ARM", "arm"},
                  {"MIPS", "mips"},
                  {"MIPS64", "mips64"},
                  {"X86_32", "x86-32"},
                  {"X86_64", "x86-64"}});
  SetRuntimeEnum(isolate, context, runtime, "PlatformOs",
                 {{"ANDROID", "android"},
                  {"CROS", "cros"},
                  {"FUCHSIA", "fuchsia"},
                  {"LINUX", "linux"},
                  {"MAC", "mac"},
                  {"OPENBSD", "openbsd"},
                  {"WIN", "win"}});
  SetRuntimeEnum(isolate, context, runtime, "RequestUpdateCheckStatus",
                 {{"NO_UPDATE", "no_update"},
                  {"THROTTLED", "throttled"},
                  {"UPDATE_AVAILABLE", "update_available"}});
  content::GetOrCreateChromeObject(isolate, context)
      ->Set(context, gin::StringToV8(isolate, "runtime"), runtime)
      .Check();
}

// In every script context of the frame, as ChromeRenderFrameObserver
// installs them. Deletes itself with the frame.
class ChromeObject : public content::RenderFrameObserver {
 public:
  explicit ChromeObject(content::RenderFrame* render_frame)
      : content::RenderFrameObserver(render_frame) {}

  void DidCreateScriptContext(v8::Local<v8::Context> context,
                              int32_t world_id) override {
    LoadTimesBindings::Install(context);
    if (world_id == 0) {
      InstallLegacyApp(context);
      if (base::CommandLine::ForCurrentProcess()->HasSwitch(
              "zebkit-chrome-runtime")) {
        InstallRuntime(context);
      }
    }
  }

  void OnDestruct() override { delete this; }
};

}  // namespace

void InstallChromeObject(content::RenderFrame* render_frame) {
  new ChromeObject(render_frame);
}

}  // namespace zebkit
