// What the engine's content clients answer that is not a hook of the
// application's: Chromium's content layer asks of every embedder (engine.h).

#ifdef UNSAFE_BUFFERS_BUILD
#pragma allow_unsafe_buffers
#endif

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/base_switches.h"
#include "base/command_line.h"
#include "base/containers/flat_set.h"
#include "base/feature_list.h"
#include "base/files/file_path.h"
#include "base/logging.h"
#include "base/metrics/field_trial.h"
#include "base/no_destructor.h"
#include "base/path_service.h"
#include "base/task/sequenced_task_runner.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_split.h"
#include "base/version_info/version_info.h"
#include "build/build_config.h"
#include "components/custom_handlers/protocol_handler_registry.h"
#include "components/custom_handlers/protocol_handler_throttle.h"
#include "components/embedder_support/user_agent_utils.h"
#include "components/network_hints/browser/simple_network_hints_handler_impl.h"
#include "components/network_hints/renderer/web_prescient_networking_impl.h"
#include "components/performance_manager/embedder/binders.h"
#include "components/performance_manager/embedder/performance_manager_registry.h"
#include "content/public/browser/browser_context.h"
#include "content/public/browser/generated_code_cache_settings.h"
#include "content/public/browser/navigation_controller.h"
#include "content/public/browser/navigation_ui_data.h"
#include "content/public/browser/service_worker_version_base_info.h"
#include "content/public/browser/web_contents.h"
#include "content/public/browser/page_navigator.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/site_instance.h"
#include "content/public/common/content_features.h"
#include "content/public/common/content_switch_dependent_feature_overrides.h"
#include "content/public/common/content_switches.h"
#include "content/public/common/url_constants.h"
#include "content/public/common/web_identity.h"
#include "content/public/renderer/render_thread.h"
#include "mojo/public/cpp/bindings/binder_map.h"
#include "mojo/public/cpp/bindings/self_owned_receiver.h"
#include "net/base/features.h"
#include "net/base/net_errors.h"
#include "net/dns/public/dns_over_https_config.h"
#include "net/dns/public/secure_dns_mode.h"
#include "services/network/public/mojom/network_service.mojom.h"
#include "third_party/blink/public/common/associated_interfaces/associated_interface_registry.h"
#include "third_party/blink/public/common/user_agent/user_agent_metadata.h"
#include "third_party/blink/public/common/loader/url_loader_throttle.h"
#include "third_party/blink/public/mojom/badging/badging.mojom.h"
#include "third_party/blink/public/platform/url_loader_throttle_provider.h"
#include "third_party/blink/public/platform/web_url_error.h"
#include "third_party/blink/public/web/modules/credentialmanagement/throttle_helper.h"
#include "third_party/blink/public/web/web_local_frame.h"
#include "url/gurl.h"
#include "url/origin.h"
#include "v8/include/v8-initialization.h"
#include "v8/include/v8.h"
#include "zebkit/engine/library_page.h"
#include "zebkit/engine/automation.h"
#include "zebkit/engine/automation.mojom.h"
#include "zebkit/engine/renderer_hooks.h"
#include "zebkit/engine/call.h"
#include "zebkit/engine/engine.h"
#include "zebkit/engine/page_call.mojom.h"
#include "zebkit/engine/profile.h"
#include "zebkit/engine/share.h"
#include "zebkit/engine/protocol_handlers.h"
#include "zebkit/engine/speech_delegate.h"
#include "net/http/http_util.h"
#include "zebkit/engine/startup_settings.h"
#include "zebkit/engine/view.h"
#include "zebkit/engine/window.h"

#if (BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_CHROMEOS)) && \
    (defined(ARCH_CPU_X86_64) || defined(ARCH_CPU_ARM64))
#define ENABLE_WEB_ASSEMBLY_TRAP_HANDLER_LINUX
#include "base/debug/stack_trace.h"
#include "v8/include/v8-wasm-trap-handler-posix.h"
#endif

#if BUILDFLAG(IS_MAC)
#include "services/device/public/cpp/geolocation/geolocation_system_permission_manager.h"
#endif

#if BUILDFLAG(IS_WIN)
#include "content/public/browser/security_principal.h"
#include "media/mojo/mojom/media_foundation_preferences.mojom.h"
#include "media/mojo/services/media_foundation_preferences.h"
#endif

namespace zebkit {

namespace {

using performance_manager::PerformanceManagerRegistry;

BrowserClient* g_browser_client = nullptr;

// Sandbox launchers can request these paths after the UI thread has
// destroyed the default Profile. Use the same root without touching it.
std::optional<base::FilePath> UserDataRoot() {
  base::FilePath root;
  if (!base::PathService::Get(kUserDataPath, &root))
    return std::nullopt;
  return root;
}

void BindNetworkHintsHandler(
    content::RenderFrameHost* frame,
    mojo::PendingReceiver<network_hints::mojom::NetworkHintsHandler> receiver) {
  // A library's page resolves and connects to nothing ahead (library_page.cc).
  if (IsLibraryPageFrame(frame))
    return;
  network_hints::SimpleNetworkHintsHandlerImpl::Create(frame, std::move(receiver));
}

// Blink exposes navigator.setAppBadge / clearAppBadge on Window and
// ServiceWorker contexts and requests blink.mojom.BadgeService on desktop
// platforms. Chromium binds it only in chrome/, not content/; without a binder
// BrowserInterfaceBroker terminates the renderer with bad_message 123.
class NoOpBadgeService : public blink::mojom::BadgeService {
 public:
  void SetBadge(blink::mojom::BadgeValuePtr) override {}
  void ClearBadge() override {}
};

void BindBadgeServiceForFrame(
    content::RenderFrameHost*,
    mojo::PendingReceiver<blink::mojom::BadgeService> receiver) {
  mojo::MakeSelfOwnedReceiver(std::make_unique<NoOpBadgeService>(),
                              std::move(receiver));
}

void BindBadgeServiceForServiceWorker(
    const content::ServiceWorkerVersionBaseInfo&,
    mojo::PendingReceiver<blink::mojom::BadgeService> receiver) {
  mojo::MakeSelfOwnedReceiver(std::make_unique<NoOpBadgeService>(),
                              std::move(receiver));
}

#if BUILDFLAG(IS_WIN)
void BindMediaFoundationPreferences(
    content::RenderFrameHost* frame,
    mojo::PendingReceiver<media::mojom::MediaFoundationPreferences> receiver) {
  MediaFoundationPreferencesImpl::Create(
      frame->GetSiteInstance()->GetSecurityPrincipal().GetDeprecatedSiteURL(),
      base::NullCallback(), std::move(receiver));
}
#endif

}  // namespace

BrowserClient* BrowserClient::Get() {
  return g_browser_client;
}

BrowserClient::BrowserClient() {
  g_browser_client = this;
}

BrowserClient::~BrowserClient() {
  g_browser_client = nullptr;
}

Profile* BrowserClient::browser_context() {
  return main_parts_->browser_context();
}

Profile* BrowserClient::off_the_record_browser_context() {
  return main_parts_->off_the_record_browser_context();
}

// The features of the command line (--enable-features, --disable-features, and
// those its other switches imply) and the field trials it forces: the engine
// runs with Chromium's default features, as a browser does.
void BrowserClient::CreateFeatureListAndFieldTrials() {
  const base::CommandLine& command_line = *base::CommandLine::ForCurrentProcess();
  // Child processes are sent the trials in this list.
  static base::NoDestructor<base::FieldTrialList> field_trial_list;
  base::FieldTrialList::CreateTrialsFromString(
      command_line.GetSwitchValueASCII(switches::kForceFieldTrials));
  auto feature_list = std::make_unique<base::FeatureList>();
  feature_list->InitFromCommandLine(
      command_line.GetSwitchValueASCII(switches::kEnableFeatures),
      command_line.GetSwitchValueASCII(switches::kDisableFeatures));
  feature_list->RegisterExtraFeatureOverrides(
      content::GetSwitchDependentFeatureOverrides(command_line));
  base::FeatureList::SetInstance(std::move(feature_list));
}

bool BrowserClient::HasCustomSchemeHandler(content::BrowserContext* browser_context,
                                           const std::string& scheme) {
  auto* registry = ProtocolHandlers::GetForBrowserContext(browser_context);
  return registry && registry->IsHandledProtocol(scheme);
}

std::vector<std::unique_ptr<blink::URLLoaderThrottle>>
BrowserClient::CreateURLLoaderThrottles(
    const network::ResourceRequest& request,
    content::BrowserContext* browser_context,
    const base::RepeatingCallback<content::WebContents*()>& wc_getter,
    content::NavigationUIData* navigation_ui_data,
    content::FrameTreeNodeId frame_tree_node_id,
    std::optional<int64_t> navigation_id) {
  std::vector<std::unique_ptr<blink::URLLoaderThrottle>> result;
  if (auto* registry = ProtocolHandlers::GetForBrowserContext(browser_context)) {
    result.push_back(
        std::make_unique<custom_handlers::ProtocolHandlerThrottle>(*registry));
  }
  return result;
}

device::GeolocationSystemPermissionManager*
BrowserClient::GetGeolocationSystemPermissionManager() {
#if BUILDFLAG(IS_MAC)
  // The global one, which the embedder sets as Chrome does (the system's).
  return device::GeolocationSystemPermissionManager::GetInstance();
#else
  return nullptr;
#endif
}

std::string BrowserClient::GetDefaultDownloadName() {
  return "download";
}

content::GeneratedCodeCacheSettings BrowserClient::GetGeneratedCodeCacheSettings(
    content::BrowserContext* context) {
  // Size 0 has disk_cache pick one from the disk's size.
  return content::GeneratedCodeCacheSettings(true, 0, context->GetPath());
}

content::SpeechRecognitionManagerDelegate*
BrowserClient::CreateSpeechRecognitionManagerDelegate() {
  return new SpeechDelegate();
}

void BrowserClient::ExposeInterfacesToRenderer(
    service_manager::BinderRegistry* registry,
    blink::AssociatedInterfaceRegistry* associated_registry,
    content::RenderProcessHost* render_process_host) {
  RegisterHookHost(registry, render_process_host);
  PerformanceManagerRegistry::GetInstance()->CreateProcessNode(render_process_host);
  PerformanceManagerRegistry::GetInstance()
      ->GetBinders()
      .ExposeInterfacesToRendererProcess(registry, render_process_host);
}

void BrowserClient::ExposeInterfacesToChild(
    mojo::BinderMapWithContext<content::BrowserChildProcessHost*>* map) {
  PerformanceManagerRegistry::GetInstance()
      ->GetBinders()
      .ExposeInterfacesToBrowserChildProcess(map);
}

void BrowserClient::RegisterBrowserInterfaceBindersForFrame(
    content::RenderFrameHost* render_frame_host,
    mojo::BinderMapWithContext<content::RenderFrameHost*>* map) {
  PerformanceManagerRegistry::GetInstance()
      ->GetBinders()
      .ExposeInterfacesToRenderFrame(map);
  map->Add<network_hints::mojom::NetworkHintsHandler>(&BindNetworkHintsHandler);
  map->Add<blink::mojom::ShareService>(&BindShareService);
  map->Add<blink::mojom::BadgeService>(&BindBadgeServiceForFrame);
#if BUILDFLAG(IS_WIN)
  map->Add<media::mojom::MediaFoundationPreferences>(&BindMediaFoundationPreferences);
#endif
}

void BrowserClient::RegisterBrowserInterfaceBindersForServiceWorker(
    content::BrowserContext* browser_context,
    const content::ServiceWorkerVersionBaseInfo& service_worker_version_info,
    mojo::BinderMapWithContext<const content::ServiceWorkerVersionBaseInfo&>* map) {
  map->Add<blink::mojom::BadgeService>(&BindBadgeServiceForServiceWorker);
}

void BrowserClient::OpenURL(content::SiteInstance* site_instance,
                            const content::OpenURLParams& params,
                            base::OnceCallback<void(content::WebContents*)> callback) {
  // A service worker's clients.openWindow(), which has no page behind it: a
  // view of a page of the worker's origin in its context, whose kind, popup
  // options, handler and popup policy are used; none without such a page.
  content::BrowserContext* context = site_instance->GetBrowserContext();
  if (!params.initiator_origin) {
    std::move(callback).Run(nullptr);
    return;
  }
  const url::Origin& worker = *params.initiator_origin;
  // The oldest such view, the same one each time: a window the worker opened
  // is a page of its origin too, and does not take the policy over.
  zebkit_view* view = nullptr;
  for (zebkit_view* each : zebkit_view::Views()) {
    content::WebContents* source = each->web_contents();
    if (source && source->GetBrowserContext() == context &&
        source->GetPrimaryMainFrame()->GetLastCommittedOrigin().IsSameOriginWith(worker) &&
        (!view || each->created_ < view->created_))
      view = each;
  }
  if (!view) {
    std::move(callback).Run(nullptr);
    return;
  }
  // Only a view that blocks every popup refuses it: openWindow() carries no
  // user gesture here (the worker's activation, from a notification click,
  // is checked in the renderer before the request is sent), so "without a
  // gesture" would refuse every one.
  if (zebkit_view_get_popup_policy(view) == ZEBKIT_POPUP_POLICY_BLOCK) {
    std::move(callback).Run(nullptr);
    return;
  }
  Window* window = Window::OpenFrom(view->web_contents(), nullptr, params.url, params.disposition,
                                    params.user_gesture);
  content::WebContents* opened = window ? window->web_contents() : nullptr;
  if (opened)
    opened->GetController().LoadURLWithParams(
        content::NavigationController::LoadURLParams(params));
  std::move(callback).Run(opened);
}

base::DictValue BrowserClient::GetNetLogConstants() {
  base::DictValue client;
  client.Set("name", "zebkit");
  base::DictValue constants;
  constants.Set("clientInfo", std::move(client));
  return constants;
}

base::FilePath BrowserClient::GetSandboxedStorageServiceDataDirectory() {
  return UserDataRoot().value_or(base::FilePath());
}

base::FilePath BrowserClient::GetFirstPartySetsDirectory() {
  return UserDataRoot().value_or(base::FilePath());
}

std::optional<base::FilePath> BrowserClient::GetLocalTracesDirectory() {
  return UserDataRoot();
}

blink::UserAgentMetadata BrowserClient::GetUserAgentMetadata() {
  blink::UserAgentMetadata metadata = embedder_support::GetUserAgentMetadata();
  const base::CommandLine& command_line =
      *base::CommandLine::ForCurrentProcess();
  // Default is Chromium's own metadata. Embedders may opt into a custom brand
  // or metadata via --zebkit-ua-brand / --zebkit-ua-metadata (or startup
  // settings userAgentMetadata).
  if (command_line.HasSwitch("zebkit-ua-brand")) {
    const std::string brand = command_line.GetSwitchValueASCII("zebkit-ua-brand");
    int major_version = 0;
    if (!brand.empty() && net::HttpUtil::IsValidHeaderValue(brand) &&
        base::StringToInt(version_info::GetMajorVersionNumber(),
                          &major_version)) {
      metadata.brand_version_list =
          embedder_support::GenerateBrandVersionList(
              major_version, brand, version_info::GetMajorVersionNumber(),
              blink::UserAgentBrandVersionType::kMajorVersion);
      metadata.brand_full_version_list =
          embedder_support::GenerateBrandVersionList(
              major_version, brand,
              std::string(version_info::GetVersionNumber()),
              blink::UserAgentBrandVersionType::kFullVersion);
    }
  }
  if (command_line.HasSwitch("zebkit-ua-metadata")) {
    const std::string json =
        command_line.GetSwitchValueASCII("zebkit-ua-metadata");
    ApplyUserAgentMetadataJson(json, &metadata, nullptr);
  }
  return metadata;
}

void BrowserClient::OnNetworkServiceCreated(network::mojom::NetworkService* network_service) {
  if (base::FeatureList::IsEnabled(net::features::kAsyncDns)) {
    network_service->ConfigureStubHostResolver(
        net::InsecureDnsMode::kEnabledBuiltIn,
        base::FeatureList::IsEnabled(net::features::kHappyEyeballsV3),
        net::SecureDnsMode::kAutomatic, net::DnsOverHttpsConfig(),
        /*additional_dns_types_enabled=*/true,
        /*fallback_doh_nameservers=*/{});
  }
}

std::vector<base::FilePath> BrowserClient::GetNetworkContextsParentDirectory() {
  if (auto root = UserDataRoot())
    return {*root};
  return {};
}

bool BrowserClient::HasErrorPage(int http_status_code) {
  return http_status_code >= 400 && http_status_code < 600;
}

void BrowserClient::OnWebContentsCreated(content::WebContents* web_contents) {
  PerformanceManagerRegistry::GetInstance()->MaybeCreatePageNodeForWebContents(
      web_contents);
}

// ---- The renderer --------------------------------------------------------

namespace {

// A site's signing in, which FedCM reads from its responses' headers: for
// --zebkit-fedcm (engine.cc).
class ThrottleProvider : public blink::URLLoaderThrottleProvider {
 public:
  ThrottleProvider()
      : main_thread_task_runner_(content::RenderThread::IsMainThread()
                                     ? base::SequencedTaskRunner::GetCurrentDefault()
                                     : nullptr) {}
  explicit ThrottleProvider(scoped_refptr<base::SequencedTaskRunner> task_runner)
      : main_thread_task_runner_(std::move(task_runner)) {}

  std::unique_ptr<blink::URLLoaderThrottleProvider> Clone() override {
    return std::make_unique<ThrottleProvider>(main_thread_task_runner_);
  }

  std::vector<std::unique_ptr<blink::URLLoaderThrottle>> CreateThrottles(
      base::optional_ref<const blink::LocalFrameToken> local_frame_token,
      const network::ResourceRequest& request) override {
    std::vector<std::unique_ptr<blink::URLLoaderThrottle>> throttles;
    if (local_frame_token.has_value()) {
      auto throttle = content::MaybeCreateIdentityUrlLoaderThrottle(
          base::BindRepeating(
              [](const blink::LocalFrameToken& token,
                 const scoped_refptr<base::SequencedTaskRunner> task_runner,
                 network::mojom::RequestDestination destination,
                 const std::optional<url::Origin>& initiator,
                 const url::Origin& idp_origin,
                 blink::mojom::IdpSigninStatus status) {
                if (content::RenderThread::IsMainThread()) {
                  blink::SetIdpSigninStatus(token, idp_origin, status);
                } else if (task_runner) {
                  task_runner->PostTask(FROM_HERE,
                                        base::BindOnce(&blink::SetIdpSigninStatus,
                                                       token, idp_origin, status));
                }
              },
              local_frame_token.value(), main_thread_task_runner_),
          content::GetSetLoginHeaderInProcessParser());
      if (throttle)
        throttles.push_back(std::move(throttle));
    }
    return throttles;
  }

  void SetOnline(bool is_online) override {}

 private:
  scoped_refptr<base::SequencedTaskRunner> main_thread_task_runner_;
};

}  // namespace

void RendererClient::SetUpWebAssemblyTrapHandler() {
#if BUILDFLAG(IS_WIN) || BUILDFLAG(IS_MAC)
  content::ContentRendererClient::SetUpWebAssemblyTrapHandler();
#elif defined(ENABLE_WEB_ASSEMBLY_TRAP_HANDLER_LINUX)
  // No crash reporter: V8's own handler, unless in-process stack dumps have
  // the signal first, and then through them.
  if (base::CommandLine::ForCurrentProcess()->HasSwitch(
          switches::kDisableInProcessStackTraces)) {
    v8::V8::EnableWebAssemblyTrapHandler(/*use_v8_signal_handler=*/true);
  } else if (base::debug::SetStackDumpFirstChanceCallback(
                 v8::TryHandleWebAssemblyTrapPosix)) {
    v8::V8::EnableWebAssemblyTrapHandler(/*use_v8_signal_handler=*/false);
  }
#else
  v8::V8::EnableWebAssemblyTrapHandler(/*use_v8_signal_handler=*/true);
#endif
}

void RendererClient::PrepareErrorPage(
    content::RenderFrame* render_frame,
    const blink::WebURLError& error,
    const std::string& http_method,
    content::mojom::AlternativeErrorPageOverrideInfoPtr alternative_error_page_info,
    std::string* error_html) {
  if (error_html && error_html->empty()) {
    *error_html =
        "<head><title>Error</title></head><body>Could not load the requested "
        "resource.<br/>Error code: " +
        base::NumberToString(error.reason()) +
        (error.reason() < 0 ? " (" + net::ErrorToString(error.reason()) + ")"
                            : "") +
        "</body>";
  }
}

void RendererClient::PrepareErrorPageForHttpStatusError(
    content::RenderFrame* render_frame,
    const blink::WebURLError& error,
    const std::string& http_method,
    int http_status,
    content::mojom::AlternativeErrorPageOverrideInfoPtr alternative_error_page_info,
    std::string* error_html) {
  if (error_html) {
    *error_html =
        "<head><title>Error</title></head><body>Server returned HTTP status " +
        base::NumberToString(http_status) + "</body>";
  }
}

std::unique_ptr<blink::URLLoaderThrottleProvider>
RendererClient::CreateURLLoaderThrottleProvider(
    blink::URLLoaderThrottleProviderType provider_type) {
  return std::make_unique<ThrottleProvider>();
}

std::unique_ptr<blink::WebPrescientNetworking> RendererClient::CreatePrescientNetworking(
    content::RenderFrame* render_frame) {
  return std::make_unique<network_hints::WebPrescientNetworkingImpl>(render_frame);
}

// What every frame of a page has, in its renderer and in the browser.

void RendererClient::DidInitializeWorkerContextOnWorkerThread(
    v8::Local<v8::Context> context) {
  ObserveHookWorker();
  AutomationWorkerStarted(context);
}

void RendererClient::RenderFrameCreated(content::RenderFrame* render_frame) {
  ObserveHookContexts(render_frame);
  InstallPrintAgent(render_frame);
  InstallChromeObject(render_frame);
  InstallMediaCaptureAgent(render_frame);
  InstallAutomationAgent(render_frame);
  InstallPageCallAgent(render_frame);
  InstallLibraryPageAgent(render_frame);  // a JavaScript library's page's heap
}

void BrowserClient::RegisterAssociatedInterfaceBindersForRenderFrameHost(
    content::RenderFrameHost& render_frame_host,
    blink::AssociatedInterfaceRegistry& associated_registry) {
  AddPrintBinder(render_frame_host, associated_registry);
  associated_registry.AddInterface<mojom::AutomationHost>(
      base::BindRepeating(&BindAutomationHost, &render_frame_host));
  associated_registry.AddInterface<mojom::PageCallHost>(
      base::BindRepeating(&BindPageCallHost, &render_frame_host));
}

bool BrowserClient::IsCrossOriginSubframeAllowedToShowFilePicker(
    content::RenderFrameHost* rfh,
    const url::Origin& origin) {
  if (!rfh || !rfh->IsActive())
    return false;
  content::WebContents* contents =
      content::WebContents::FromRenderFrameHost(rfh);
  if (!contents || !contents->GetOuterWebContents())
    return false;
  content::RenderFrameHost* main_frame = contents->GetPrimaryMainFrame();
  return main_frame && main_frame->IsActive() &&
         !main_frame->GetLastCommittedOrigin().opaque() &&
         main_frame->GetLastCommittedOrigin() == origin;
}

}  // namespace zebkit
