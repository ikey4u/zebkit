#include "zebkit/engine/include/zebkit/automation.h"

#include <set>
#include <string>
#include <utility>

#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversions.h"
#include "base/task/single_thread_task_runner.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "base/unguessable_token.h"
#include "content/public/browser/navigation_handle.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/weak_document_ptr.h"
#include "content/public/browser/web_contents.h"
#include "content/public/common/isolated_world_ids.h"
#include "zebkit/engine/c_api_util.h"
#include "zebkit/engine/engine.h"
#include "zebkit/engine/hook_log.h"
#include "zebkit/engine/view.h"

namespace {
using Tools = std::set<std::string>;
constexpr int kExposureWorld = content::ISOLATED_WORLD_ID_CONTENT_END + 3;

// Element references live only in the main frame's isolated world. They are
// session-specific and a new read invalidates the previous set. Neither a CSS
// selector nor an expression is accepted from the caller.
constexpr char kAction[] = R"js(((key, action, args) => {
  const visible = el => el.isConnected && el.checkVisibility({visibilityProperty:true,opacityProperty:true})
      && el.getClientRects().length;
  if (action === 'page_read') {
    const refs = globalThis[key] = new Map();
    const elements = [];
    const nodes = document.querySelectorAll('button,a[href],textarea,input,select,[role="button"],[contenteditable]:not([contenteditable=false])');
    for (const el of nodes) {
      if (!visible(el) || el.disabled || el.matches('input[type=password],input[type=file]')) continue;
      const ref = 'e' + crypto.getRandomValues(new Uint32Array(2)).join('');
      refs.set(ref, new WeakRef(el));
      elements.push({ref, tag:el.localName,
        label:(el.getAttribute('aria-label') || el.innerText || el.placeholder || '').slice(0,120)});
      if (elements.length === 100) break;
    }
    return {untrusted:true, text:(document.body?.innerText || '').slice(0,8192), elements};
  }
  if (action === 'page_scroll') {
    scrollBy(0, args.deltaY);
    return {done:true};
  }
  const el = globalThis[key]?.get(args.ref)?.deref();
  if (!el || !visible(el) || el.disabled || el.matches('input[type=password],input[type=file]'))
    return {error:'invalid or stale reference'};
  if (action === 'page_click') {
    el.click();
  } else {
    if (el.isContentEditable && el.hasAttribute('contenteditable')) {
      el.textContent = args.text;
    } else {
      const input = el instanceof HTMLInputElement;
      if (el.readOnly || !(el instanceof HTMLTextAreaElement ||
          (input && ['text','search','email','url','tel','number'].includes(el.type))))
        return {error:'expected an editable text control'};
      const proto = input ? HTMLInputElement.prototype : HTMLTextAreaElement.prototype;
      Object.getOwnPropertyDescriptor(proto, 'value').set.call(el, args.text);
    }
    el.dispatchEvent(new InputEvent('input', {bubbles:true, inputType:'insertText', data:args.text}));
    el.dispatchEvent(new Event('change', {bubbles:true}));
  }
  return {done:true};
}))js";

struct Limits {
  int ttl = 600;
  int calls_per_second = 0;
  int max_result_bytes = 128 * 1024;
};

bool ParsePolicy(const base::DictValue& policy, const url::Origin& origin,
                 Tools* tools, Tools* confirm, Limits* limits, char** error) {
  for (const auto [key, value] : policy) {
    if (key != "version" && key != "profile" && key != "tools" && key != "confirm" &&
        key != "origins" && key != "ttlSeconds" && key != "callsPerSecond" &&
        key != "maxResultBytes")
      return zebkit::SetError(error, "unsupported exposure policy: " + std::string(key));
  }
  const auto* profile = policy.FindString("profile");
  if (policy.FindInt("version") != 1 || !profile)
    return zebkit::SetError(error, "expected version 1 and profile");
  if (*profile == "full")
    return zebkit::SetError(error, "full requires hook delegation, unavailable in this build");
  const Tools page = {"page_read", "page_click", "page_type", "page_scroll"};
  if (*profile == "interactive")
    *tools = page;
  else if (*profile != "custom" && *profile != "telemetry")
    return zebkit::SetError(error, "unknown profile");
  const Tools diagnostics = {"navigation_result", "event_counts"};
  if (*profile != "custom")
    tools->insert(diagnostics.begin(), diagnostics.end());
  if (policy.contains("origins")) {
    auto* origins = policy.FindList("origins");
    if (!origins || !origins->contains(origin.Serialize()))
      return zebkit::SetError(error, "current origin is not allowed");
  }
  auto limit = [&](const char* key, int maximum, int* target) {
    if (!policy.contains(key))
      return true;
    auto value = policy.FindInt(key);
    if (!value || *value < 1 || *value > maximum)
      return zebkit::SetError(error, std::string("invalid limit: ") + key);
    *target = *value;
    return true;
  };
  if (!limit("ttlSeconds", 86400, &limits->ttl) ||
      !limit("callsPerSecond", 10000, &limits->calls_per_second) ||
      !limit("maxResultBytes", 128 * 1024, &limits->max_result_bytes))
    return false;
  if (policy.contains("tools")) {
    auto* list = policy.FindList("tools");
    if (!list || *profile == "telemetry")
      return zebkit::SetError(error, "tools require a list and a non-telemetry profile");
    tools->clear();
    for (const auto& name : *list) {
      if (!name.is_string() || (!page.contains(name.GetString()) && !diagnostics.contains(name.GetString())))
        return zebkit::SetError(error, "unsupported tools entry");
      tools->insert(name.GetString());
    }
  }
  if (*profile == "custom" && !policy.contains("tools"))
    return zebkit::SetError(error, "custom requires an explicit tools list");
  for (const auto* name : {"page_click", "page_type"})
    if (tools->contains(name))
      confirm->insert(name);
  if (policy.contains("confirm")) {
    auto* list = policy.FindList("confirm");
    if (!list)
      return zebkit::SetError(error, "expected confirm list");
    for (const auto& name : *list) {
      if (!name.is_string() || !tools->contains(name.GetString()))
        return zebkit::SetError(error, "unknown confirm entry");
      confirm->insert(name.GetString());
    }
  }
  return true;
}
}  // namespace

struct zebkit_exposure final : content::WebContentsObserver {
  explicit zebkit_exposure(zebkit_view* view)
      : WebContentsObserver(view->web_contents()),
        document(web_contents()->GetPrimaryMainFrame()->GetWeakDocumentPtr()) {}
  ~zebkit_exposure() override = default;

  void DidFinishNavigation(content::NavigationHandle* nav) override {
    if (!nav->IsInPrimaryMainFrame())
      return;
    if (!nav->HasCommitted())
      ++cancelled;
    else if (nav->IsSameDocument())
      ++same_document;
    else
      Revoke();
  }

  bool AllowCall() {
    if (!limits.calls_per_second)
      return true;
    const auto now = base::TimeTicks::Now();
    if (now >= next_window) {
      next_window = now + base::Seconds(1);
      calls = 0;
    }
    if (calls >= limits.calls_per_second)
      return false;
    ++calls;
    return true;
  }
  void WebContentsDestroyed() override { Revoke(); }

  void Revoke() {
    Observe(nullptr);
    expiry.Stop();
    weak.InvalidateWeakPtrs();
    tools.clear();
    Finish(base::Value());
  }

  content::RenderFrameHost* Frame() const {
    auto* frame = document.AsRenderFrameHostIfValid();
    return web_contents() && frame && frame == web_contents()->GetPrimaryMainFrame() &&
        frame->IsRenderFrameLive() && frame->IsActive() && base::TimeTicks::Now() < deadline
        ? frame : nullptr;
  }

  // A refusal is final. Successful replies must still be authorized when
  // delivered, even if the operation completed synchronously.
  static void Deliver(base::WeakPtr<zebkit_exposure> grant, zebkit_result_func callback,
                      void* data, std::string tool, std::string json, std::string error) {
    if (!error.empty())
      return callback(nullptr, nullptr, error.c_str(), data);
    if (!grant || !grant->Frame())
      return callback(nullptr, nullptr, "session revoked", data);
    if (tool == "list") {
      base::ListValue list;
      for (const auto& name : grant->tools) {
        base::DictValue item;
        item.Set("name", name);
        item.Set("confirm", grant->confirm.contains(name));
        list.Append(std::move(item));
      }
      json = *base::WriteJson(list);
    } else if (tool != "check" && !grant->tools.contains(tool)) {
      return callback(nullptr, nullptr, "tool not granted", data);
    }
    callback(nullptr, json.c_str(), nullptr, data);
  }

  void Finish(base::Value result) {
    if (!pending)
      return;
    auto reply = std::move(pending);
    if (!Frame())
      return std::move(reply).Run(nullptr, "session revoked");
    if (!result.is_dict())
      return std::move(reply).Run(nullptr, "page operation failed");
    if (auto* reason = result.GetDict().FindString("error"))
      return std::move(reply).Run(nullptr, reason->c_str());
    auto json = base::WriteJson(result);
    if (!json || json->size() > static_cast<size_t>(limits.max_result_bytes))
      return std::move(reply).Run(nullptr, "result too large");
    std::move(reply).Run(json->c_str(), nullptr);
  }

  content::WeakDocumentPtr document;
  const std::string key = base::UnguessableToken::Create().ToString();
  Limits limits;
  int calls = 0;
  int same_document = 0;
  int cancelled = 0;
  base::TimeTicks next_window;
  Tools tools;
  Tools confirm;
  base::TimeTicks deadline;
  base::OneShotTimer expiry;
  base::OnceCallback<void(const char*, const char*)> pending;
  base::WeakPtrFactory<zebkit_exposure> weak{this};
};

zebkit_exposure* zebkit_view_expose(zebkit_view* view, const char* policy, char** error) {
  if (error)
    *error = nullptr;
  if (!zebkit::LiveView(view) || !policy) {
    zebkit::SetError(error, "expected a view and policy on the engine thread");
    return nullptr;
  }
  auto dict = base::JSONReader::ReadDict(policy, base::JSON_PARSE_RFC);
  auto* frame = view->web_contents()->GetPrimaryMainFrame();
  if (!dict || !frame->IsRenderFrameLive() || frame->GetLastCommittedOrigin().opaque()) {
    zebkit::SetError(error, "expected a policy object and a document with an origin");
    return nullptr;
  }
  auto session = std::make_unique<zebkit_exposure>(view);
  if (!ParsePolicy(*dict, frame->GetLastCommittedOrigin(), &session->tools,
                   &session->confirm, &session->limits, error))
    return nullptr;
  session->deadline = base::TimeTicks::Now() + base::Seconds(session->limits.ttl);
  session->expiry.Start(FROM_HERE, base::Seconds(session->limits.ttl), session.get(),
                        &zebkit_exposure::Revoke);
  zebkit::HookLog("exposure.start", "{}");
  return session.release();
}

void zebkit_exposure_call(zebkit_exposure* session, const char* name, const char* arguments,
                          bool approved, zebkit_result_func func, void* data) {
  if (!func)
    return;
  if (!zebkit::CurrentlyOnEngineThread())
    return func(nullptr, nullptr, "expected engine thread", data);
  std::string action = name ? name : "";
  auto reply = base::BindOnce(
      [](base::WeakPtr<zebkit_exposure> grant, zebkit_result_func callback, void* context,
         std::string tool, const char* result, const char* error) {
        base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
            FROM_HERE, base::BindOnce(&zebkit_exposure::Deliver, grant, callback, context,
                                      std::move(tool), std::string(result ? result : ""),
                                      std::string(error ? error : "")));
      }, session ? session->weak.GetWeakPtr() : base::WeakPtr<zebkit_exposure>(), func, data, action);
  auto reject = [&](const char* message) { std::move(reply).Run(nullptr, message); };
  if (!session || !session->Frame())
    return reject("session revoked");
  if (action == "check" || action == "list")
    return std::move(reply).Run("true", nullptr);
  if (!session->tools.contains(action))
    return reject("tool not granted");
  if (session->confirm.contains(action) && !approved)
    return reject("host approval required");
  if (session->pending)
    return reject("operation in progress");
  auto args = base::JSONReader::ReadDict(arguments ? arguments : "{}", base::JSON_PARSE_RFC);
  if (!args)
    return reject("expected argument object");
  size_t expected = 0;
  if (action == "page_click" || action == "page_type") {
    auto* ref = args->FindString("ref");
    if (!ref || ref->size() > 24 || !ref->starts_with("e"))
      return reject("expected element ref");
    ++expected;
    if (action == "page_type") {
      auto* text = args->FindString("text");
      if (!text || text->size() > 4096)
        return reject("expected text up to 4096 bytes");
      ++expected;
    }
  } else if (action == "page_scroll") {
    const int delta = args->FindInt("deltaY").value_or(0);
    if (!delta || delta < -4096 || delta > 4096)
      return reject("invalid deltaY");
    ++expected;
  }
  if (args->size() != expected)
    return reject("unexpected argument");
  if (!session->AllowCall())
    return reject("rate limit exceeded");
  base::DictValue audit;
  audit.Set("tool", action);
  audit.Set("approved", approved);
  zebkit::HookLog("exposure.call", *base::WriteJson(audit));
  session->pending = std::move(reply);
  if (action == "navigation_result" || action == "event_counts") {
    base::DictValue result;
    if (action == "navigation_result") {
      result.Set("state", session->web_contents()->IsLoading() ? "loading" : "finished");
    } else {
      result.Set("sameDocument", session->same_document);
      result.Set("cancelled", session->cancelled);
    }
    return session->Finish(base::Value(std::move(result)));
  }
  base::ListValue parameters;
  parameters.Append(session->key);
  parameters.Append(action);
  parameters.Append(std::move(*args));
  const std::string js = std::string(kAction) + "(..." + *base::WriteJson(parameters) + ")";
  session->Frame()->ExecuteJavaScriptInIsolatedWorld(
      base::UTF8ToUTF16(js), base::BindOnce(&zebkit_exposure::Finish, session->weak.GetWeakPtr()),
      kExposureWorld);
}

bool zebkit_exposure_restrict(zebkit_exposure* session, const char* tools) {
  if (!zebkit::CurrentlyOnEngineThread() || !session || !session->Frame() || session->pending || !tools)
    return false;
  auto selection = base::JSONReader::ReadList(tools, base::JSON_PARSE_RFC);
  if (!selection)
    return false;
  Tools next;
  for (const auto& tool : *selection) {
    if (!tool.is_string() || !session->tools.contains(tool.GetString()))
      return false;
    next.insert(tool.GetString());
  }
  session->tools = std::move(next);
  zebkit::HookLog("exposure.restrict", "{}");
  return true;
}

void zebkit_exposure_close(zebkit_exposure* session) {
  if (!zebkit::CurrentlyOnEngineThread() || !session)
    return;
  session->Revoke();
  delete session;
  zebkit::HookLog("exposure.close", "{}");
}
