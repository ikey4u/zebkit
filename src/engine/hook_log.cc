#include "zebkit/engine/hook_log.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <deque>
#include <memory>
#include <utility>

#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/memory/raw_ref.h"
#include "base/numerics/safe_conversions.h"
#include "base/process/process_handle.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/synchronization/lock.h"
#include "base/threading/thread.h"
#include "base/threading/thread_restrictions.h"
#include "base/time/time.h"
#include "base/unguessable_token.h"
#include "net/base/ip_endpoint.h"
#include "net/base/net_errors.h"
#include "net/http/http_status_code.h"
#include "net/log/net_log_source.h"
#include "net/server/http_server.h"
#include "net/server/http_server_request_info.h"
#include "net/server/http_server_response_info.h"
#include "net/socket/tcp_server_socket.h"
#include "net/traffic_annotation/network_traffic_annotation.h"
#include "zebkit/engine/engine.h"
#ifndef ZEBKIT_WITHOUT_HOOK_TOOLS
#include "zebkit/engine/hook_viewer.h"
#endif
#include "zebkit/engine/include/zebkit/zebkit.h"
#include "zebkit/engine/path_utf8.h"
#include "zebkit/engine/run_hooks.h"

namespace zebkit {
namespace {

#ifndef ZEBKIT_WITHOUT_HOOK_TOOLS
constexpr net::NetworkTrafficAnnotationTag kTraffic =
    net::DefineNetworkTrafficAnnotation("zebkit_hook_viewer", R"(
      semantics {
        sender: "zebkit Hook Viewer"
        description: "Displays local diagnostic events to the operator."
        trigger: "Explicit request for a hook viewer or log replay."
        data: "Diagnostic JSON lines."
        destination: LOCAL
      }
      policy {
        cookies_allowed: NO
        setting: "Disabled unless explicitly requested."
        policy_exception_justification: "An embedder's own local endpoint."
      })");

#endif
constexpr size_t kMaxLine = 64 * 1024;
constexpr size_t kMaxBytes = 4 * 1024 * 1024;
constexpr size_t kMaxRecords = 5000;

// One writer (browser thread), one reader (viewer I/O thread). The cursor
// counts complete lines, including malformed replay lines.
class Events {
 public:
  void Push(std::string line) {
    base::AutoLock lock(lock_);
    bytes_ += line.size();
    lines_.push_back(std::move(line));
    while (lines_.size() > kMaxRecords || bytes_ > kMaxBytes) {
      bytes_ -= lines_.front().size();
      lines_.pop_front();
      ++first_;
    }
  }

  std::string Read(uint64_t after, uint64_t* next, uint64_t* lost) {
    base::AutoLock lock(lock_);
    *lost = after < first_ ? first_ - after : 0;
    *next = std::clamp(after, first_, first_ + lines_.size());
    std::string batch;
    while (*next < first_ + lines_.size() && batch.size() < 256 * 1024) {
      batch += lines_[(*next)++ - first_];
    }
    return batch;
  }

 private:
  base::Lock lock_;
  uint64_t first_ = 0;
  size_t bytes_ = 0;
  std::deque<std::string> lines_;
};

#ifndef ZEBKIT_WITHOUT_HOOK_TOOLS
class Viewer final : public net::HttpServer::Delegate {
 public:
  explicit Viewer(Events& events) : events_(events) {}
  ~Viewer() override = default;

  std::string Listen() {
    auto socket = std::make_unique<net::TCPServerSocket>(nullptr, net::NetLogSource());
    if (socket->ListenWithAddressAndPort("127.0.0.1", 0, 8) != net::OK)
      return {};
    server_ = std::make_unique<net::HttpServer>(std::move(socket), this);
    net::IPEndPoint endpoint;
    if (server_->GetLocalAddress(&endpoint) != net::OK)
      return {};
    host_ = endpoint.ToString();
    token_ = base::UnguessableToken::Create().ToString();
    return "http://" + host_ + "/#" + token_;
  }

 private:
  void OnConnect(int id) override {}
  void OnClose(int id) override {}
  void OnWebSocketRequest(int id, const net::HttpServerRequestInfo&) override {
    server_->Send404(id, kTraffic);
  }
  void OnWebSocketMessage(int, std::string) override {}

  void OnHttpRequest(int id, const net::HttpServerRequestInfo& request) override {
    const auto origin = request.GetHeaderValue("origin");
    if (request.method != "GET" || request.GetHeaderValue("host") != host_ ||
        (!origin.empty() && origin != "http://" + host_)) {
      server_->Send(id, net::HTTP_FORBIDDEN, "Forbidden", "text/plain", kTraffic);
      return;
    }
    net::HttpServerResponseInfo response;
    response.AddHeader("Cache-Control", "no-store");
    response.AddHeader("Referrer-Policy", "no-referrer");
    response.AddHeader("X-Content-Type-Options", "nosniff");
    response.AddHeader("Content-Security-Policy",
                       "default-src 'none'; script-src 'unsafe-inline'; "
                       "style-src 'unsafe-inline'; connect-src 'self'; "
                       "frame-ancestors 'none'; base-uri 'none'; form-action 'none'");
    constexpr std::string_view prefix = "/events?offset=";
    uint64_t offset;
    if (request.path == "/") {
      response.SetBody(kHookViewer, "text/html; charset=utf-8");
    } else if (request.path.starts_with(prefix) &&
               base::StringToUint64(std::string_view(request.path).substr(prefix.size()), &offset)) {
      if (request.GetHeaderValue("authorization") != "Bearer " + token_) {
        server_->Send(id, net::HTTP_FORBIDDEN, "Forbidden", "text/plain", kTraffic);
        return;
      }
      uint64_t next, lost;
      auto body = events_->Read(offset, &next, &lost);
      response.AddHeader("X-Next-Cursor", base::NumberToString(next));
      response.AddHeader("X-Missed-Events", base::NumberToString(lost));
      response.SetBody(body, "application/octet-stream");
    } else {
      server_->Send404(id, kTraffic);
      return;
    }
    server_->SendResponse(id, response, kTraffic);
  }

  raw_ref<Events> events_;
  std::string host_;
  std::string token_;
  std::unique_ptr<net::HttpServer> server_;
};

#else
struct Viewer {
  explicit Viewer(Events&) {}
  std::string Listen() { return {}; }
};
#endif

struct Session {
  Session() = default;
  ~Session() {
    if (viewer_thread.IsRunning()) {
      viewer_thread.task_runner()->DeleteSoon(FROM_HERE, std::move(viewer));
      viewer_thread.Stop();
    }
    if (writer.IsRunning())
      writer.Stop();
  }
  void Enqueue(std::string line) {
    base::AutoLock lock(lock_);
    if (line.size() + queued_.size() > kMaxBytes) {
      ++dropped_;
      return;
    }
    bool schedule = queued_.empty();
    queued_ += line;
    if (schedule)
      writer.task_runner()->PostTask(FROM_HERE, base::BindOnce(&Session::Drain, base::Unretained(this)));
  }

  void Drain() {
    std::string batch;
    uint64_t lost;
    {
      base::AutoLock lock(lock_);
      batch.swap(queued_);
      lost = std::exchange(dropped_, 0);
    }
    FILE* target = file ? file.get() : stderr;
    if (lost)
      fprintf(stderr, "zebkit: hook writer dropped %s events\n", base::NumberToString(lost).c_str());
    if (fwrite(batch.data(), 1, batch.size(), target) != batch.size() || fflush(target))
      fprintf(stderr, "zebkit: hook log write failed\n");
  }

  base::Lock lock_;
  std::string queued_;
  uint64_t dropped_ = 0;
  Events events;
  base::Thread viewer_thread{"HookViewer"};
  std::unique_ptr<Viewer> viewer;
  base::Thread writer{"HookWriter"};
  base::ScopedFILE file;
  bool replay = false;
  bool use_stderr = false;
  bool auto_open = false;
  std::string private_url;
  uint64_t seq = 0;
  std::string id;
};

Session* session = nullptr;

void Listening(std::string url) {
  if (!session)
    return;
  if (url.empty()) {
    fprintf(stderr, "zebkit: cannot start the hook viewer\n");
    NoteUncaughtScriptError();
    zebkit_quit();
    return;
  }
  if (!session->auto_open || (!session->replay && zebkit_is_headless())) {
    fprintf(stderr, "Hook Viewer: %s\n", url.c_str());
    return;
  }
  session->private_url = std::move(url);
  zebkit_open_external_async(session->private_url.c_str(),
      [](bool opened, const char*, void*) {
        if (!session)
          return;
        if (!opened)
          fprintf(stderr, "Hook Viewer: %s\n", session->private_url.c_str());
        session->private_url.clear();
      }, nullptr);
}

}  // namespace

bool PrepareHookLog(const std::string& output, const std::string& replay,
                    bool viewer, bool open, std::string* error) {
#ifdef ZEBKIT_WITHOUT_HOOK_TOOLS
  if (viewer) {
    *error = "hook viewer disabled at build time";
    return false;
  }
#endif
  if (session) {
    *error = "hook log already configured";
    return false;
  }
  if (!viewer && output.empty())
    return true;
  auto state = std::make_unique<Session>();
  state->auto_open = open;
  state->replay = !replay.empty();
  if (viewer)
    state->viewer = std::make_unique<Viewer>(state->events);
  if (!replay.empty()) {
    base::ScopedFILE file(base::OpenFile(PathFromUTF8(replay), "rb"));
    if (!file) {
      *error = "cannot read " + replay;
      return false;
    }
    std::string line;
    bool oversized = false;
    auto finish = [&] {
      if (oversized)
        state->events.Push("{\"topic\":\"log.oversize\",\"skipped\":1,"
                           "\"ts_us\":0,\"process\":\"browser\"}\n");
      else if (!line.empty())
        state->events.Push(std::move(line) + "\n");
      oversized = false;
      line.clear();
    };
    std::array<char, 16384> chunk;
    while (size_t size = fread(chunk.data(), 1, chunk.size(), file.get())) {
      std::string_view remaining(chunk.data(), size);
      while (!remaining.empty()) {
        auto end = remaining.find('\n');
        auto part = remaining.substr(0, end);
        oversized |= line.size() + part.size() > kMaxLine;
        if (!oversized)
          line.append(part);
        if (end == std::string_view::npos)
          break;
        finish();
        remaining.remove_prefix(end + 1);
      }
    }
    if (ferror(file.get())) {
      *error = "error reading " + replay;
      return false;
    }
    finish();
  }
  if (output == "stderr") {
    state->use_stderr = true;
  } else if (!output.empty()) {
    state->file.reset(base::OpenFile(PathFromUTF8(output), "ab"));
    if (!state->file) {
      *error = "cannot open " + output;
      return false;
    }
  }
  session = state.release();
  return true;
}

bool StartHookLog() {
  if (!session)
    return true;
  session->id = base::UnguessableToken::Create().ToString();
  if ((session->file || session->use_stderr) && !session->writer.Start())
    return false;
  if (session->viewer) {
    if (!session->viewer_thread.StartWithOptions(base::Thread::Options(base::MessagePumpType::IO, 0)))
      return false;
    session->viewer_thread.task_runner()->PostTaskAndReplyWithResult(
        FROM_HERE, base::BindOnce(&Viewer::Listen, base::Unretained(session->viewer.get())),
        base::BindOnce(&Listening));
  }
  return true;
}

void StopHookLog() {
  delete std::exchange(session, nullptr);
}

bool LiveHookLog() {
  return session && !session->replay;
}

static void Record(std::string topic, base::Value payload, std::string plugin,
                   int pid, std::string process, int version) {
  if (!LiveHookLog())
    return;
  base::DictValue event;
  const auto timestamp = (base::Time::Now() - base::Time::UnixEpoch()).InMicroseconds();
  event.Set("session_id", session->id);
  ++session->seq;
  event.Set("pid", pid);
  event.Set("process", std::move(process));
  event.Set("plugin", std::move(plugin));
  event.Set("config_version", version);
  if (pid != static_cast<int>(base::GetCurrentProcId()) && payload.is_dict()) {
    for (const char* key : {"frame_id", "worker_id"}) {
      if (const auto* id = payload.GetDict().Find(key))
        event.Set(key, id->Clone());
    }
  }
  event.Set("topic", std::move(topic));
  event.Set("payload", std::move(payload));
  auto encode = [&] {
    // base::Value has no int64 type. Keep the wire values integral.
    std::string json = *base::WriteJson(event);
    json.pop_back();
    return json + ",\"ts_us\":" + base::NumberToString(timestamp) +
           ",\"seq\":" + base::NumberToString(session->seq) + "}\n";
  };
  std::string line = encode();
  if (line.size() > kMaxLine) {
    event.Set("payload", base::Value());
    event.Set("topic", "log.oversize");
    event.Set("plugin", "zebkit");
    line = encode();
  }
  if (session->viewer)
    session->events.Push(line);
  if (session->writer.IsRunning())
    session->Enqueue(std::move(line));
}

void HookLog(std::string topic, std::string payload, std::string plugin) {
  if (!LiveHookLog())
    return;
  Record(std::move(topic), base::JSONReader::Read(payload, base::JSON_PARSE_RFC).value_or(base::Value()),
         std::move(plugin), static_cast<int>(base::GetCurrentProcId()), "browser", HookLogVersion());
}

void HookConfigLog(int pid, int version, int loaded, int failed) {
  base::DictValue fields;
  fields.Set("loaded", loaded);
  fields.Set("failed", failed);
  Record("renderer.configured", base::Value(std::move(fields)), "zebkit", pid, "renderer", version);
}

void HookSampleLog(int pid, int version, const char* topic, int id, bool worker,
                   const std::string& name, int value, const std::string& error) {
  base::DictValue fields;
  fields.Set(worker ? "worker_id" : "frame_id", id);
  fields.Set("event", topic);
  if (error.empty())
    fields.Set("value", value);
  else
    fields.Set("error", error);
  Record(error.empty() ? "observer.sample" : "observer.error", base::Value(std::move(fields)),
         name, pid, worker ? "worker" : "renderer", version);
}

void HookContextLog(int pid, int version, const char* topic, int64_t id, bool worker) {
  base::DictValue fields;
  const char* key = std::string_view(topic) == "renderer.dropped" ? "count"
                                                              : worker ? "worker_id" : "frame_id";
  if (base::IsValueInRangeForNumericType<int>(id))
    fields.Set(key, static_cast<int>(id));
  else
    fields.Set(key, static_cast<double>(id));
  Record(topic, base::Value(std::move(fields)), "zebkit", pid, worker ? "worker" : "renderer", version);
}

}  // namespace zebkit
