// Copyright (c) 2013 The Chromium Embedded Framework Authors. All rights
// reserved. Use of this source code is governed by a BSD-style license that
// can be found in the LICENSE file.

#include "webview_handler.h"

#include <sstream>
#include <string>
#include <iostream>
#include <chrono>
#include <unordered_map>
#include <cstdint>
#include <cstdio>
#include <cmath>

#include "include/base/cef_callback.h"
#include "include/cef_app.h"
#include "include/cef_parser.h"
#include "include/views/cef_browser_view.h"
#include "include/views/cef_window.h"
#include "include/wrapper/cef_closure_task.h"
#include "include/wrapper/cef_helpers.h"

#include <sstream>

// std::to_string fails for ints on Ubuntu 24.04:
// webview_handler.cc:86:86: error: no matching function for call to 'to_string'
// webview_handler.cc:567:24: error: no matching function for call to 'to_string'
namespace stringpatch
{
    template < typename T > std::string to_string( const T& n )
    {
        std::ostringstream stm ;
        stm << n ;
        return stm.str() ;
    }
}

#include "webview_js_handler.h"
#include "system_audio_win.h"
#include "include/cef_request_context.h"

#if defined(OS_WIN)
#include <dwmapi.h>
#endif


WebviewHandler::WebviewHandler() {

}

WebviewHandler::~WebviewHandler() {
    browser_map_.clear();
    js_callbacks_.clear();
}

// ---- 6browser patch: site permissions, screen sharing, page dialogs ----
// The host (Flutter) asks the user in its own style and remembers decisions;
// this side only forwards requests and applies the answers.

struct WebviewHandler::AudioSession {
    int id = 0;
    std::string frameId;
    std::unique_ptr<SystemAudioCapture> capture;
};

namespace {

// "https://meet.google.com/" -> "https://meet.google.com".
std::string OriginOf(const std::string& url) {
    CefURLParts parts;
    if (!CefParseURL(url, parts)) return url;
    const std::string scheme = CefString(&parts.scheme).ToString();
    const std::string host = CefString(&parts.host).ToString();
    const std::string port = CefString(&parts.port).ToString();
    if (host.empty()) return url;
    std::string origin = scheme + "://" + host;
    if (!port.empty()) origin += ":" + port;
    return origin;
}

// getUserMedia devices as the permission prompt's kinds, so the host sees
// one vocabulary for "camera" and "microphone".
uint32_t PromptKindsForMedia(uint32_t media) {
    uint32_t kinds = 0;
    if (media & CEF_MEDIA_PERMISSION_DEVICE_AUDIO_CAPTURE) kinds |= CEF_PERMISSION_TYPE_MIC_STREAM;
    if (media & CEF_MEDIA_PERMISSION_DEVICE_VIDEO_CAPTURE) kinds |= CEF_PERMISSION_TYPE_CAMERA_STREAM;
    return kinds;
}

// "screen:<index>:0" or "window:<HWND>:0", the forms
// content::DesktopMediaID::Parse accepts for native screens and windows.
bool ValidSourceId(const std::string& id) {
    std::string rest;
    if (id.rfind("screen:", 0) == 0) rest = id.substr(7);
    else if (id.rfind("window:", 0) == 0) rest = id.substr(7);
    else return false;
    const size_t colon = rest.find(':');
    if (colon == std::string::npos || rest.substr(colon) != ":0") return false;
    std::string number = rest.substr(0, colon);
    if (!number.empty() && number[0] == '-') number = number.substr(1);
    if (number.empty() || number.size() > 20) return false;
    for (char c : number) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

std::string SurfaceOf(const std::string& sourceId) {
    if (sourceId.rfind("screen:", 0) == 0) return "monitor";
    if (sourceId.rfind("window:", 0) == 0) return "window";
    return "";
}

// A screen share must follow the user's choice within this time.
constexpr auto kCaptureGrantLifetime = std::chrono::seconds(10);


}  // namespace

bool WebviewHandler::systemAudioSupported() {
    return SystemAudioCapture::IsSupported();
}

int WebviewHandler::askPermission(CefRefPtr<CefBrowser> browser, const std::string& origin,
                                  uint32_t permissions, PendingPermission pending) {
    const int id = next_permission_id_++;
    pending.browserId = browser->GetIdentifier();
    pending.permissions = permissions;
    pending_permissions_[id] = pending;
    if (onPermissionRequestEvent) {
        onPermissionRequestEvent(pending.browserId, id, origin, permissions);
    } else {
        respondPermission(id, 0);
    }
    return id;
}

void WebviewHandler::respondPermission(int requestId, int result) {
    if (!CefCurrentlyOn(TID_UI)) {
        CefPostTask(TID_UI, base::BindOnce(&WebviewHandler::respondPermission, this, requestId, result));
        return;
    }
    auto it = pending_permissions_.find(requestId);
    if (it == pending_permissions_.end()) return;
    const PendingPermission pending = it->second;
    pending_permissions_.erase(it);
    if (pending.media) {
        // getUserMedia takes all requested devices or none.
        pending.media->Continue(result == 1 ? pending.mediaRequested
                                            : static_cast<uint32_t>(CEF_MEDIA_PERMISSION_NONE));
    } else if (pending.prompt) {
        pending.prompt->Continue(result == 1   ? CEF_PERMISSION_RESULT_ACCEPT
                                 : result == 2 ? CEF_PERMISSION_RESULT_DENY
                                               : CEF_PERMISSION_RESULT_DISMISS);
    }
}

bool WebviewHandler::OnRequestMediaAccessPermission(
    CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
    const CefString& requesting_origin, uint32_t requested_permissions,
    CefRefPtr<CefMediaAccessCallback> callback) {
    CEF_REQUIRE_UI_THREAD();
    const int browserId = browser->GetIdentifier();
    constexpr uint32_t desktop = CEF_MEDIA_PERMISSION_DESKTOP_AUDIO_CAPTURE |
                                 CEF_MEDIA_PERMISSION_DESKTOP_VIDEO_CAPTURE;
    if (requested_permissions & desktop) {
        // Screen capture. Alloy has no source picker: without a source it
        // takes the whole desktop, and its "system audio" includes this
        // browser's own sound. So the page's getDisplayMedia is replaced
        // (webview_app.cc): the host's picker runs first, then the shim asks
        // for exactly the chosen screen or window, video only. That one
        // request is allowed, once; anything else is refused and closes an
        // open picker, so a page cannot slip in a source of its own.
        auto grant = capture_grants_.find(browserId);
        const bool granted =
            grant != capture_grants_.end() &&
            requested_permissions == CEF_MEDIA_PERMISSION_DESKTOP_VIDEO_CAPTURE &&
            frame && grant->second.frameId == frame->GetIdentifier().ToString() &&
            std::chrono::steady_clock::now() < grant->second.expires;
        if (grant != capture_grants_.end()) capture_grants_.erase(grant);
        if (!granted) {
            cancelCapturePick(browserId);
            audio_allowed_.erase(browserId);
        }
        callback->Continue(granted ? static_cast<uint32_t>(CEF_MEDIA_PERMISSION_DESKTOP_VIDEO_CAPTURE)
                                   : static_cast<uint32_t>(CEF_MEDIA_PERMISSION_NONE));
        return true;
    }
    constexpr uint32_t devices = CEF_MEDIA_PERMISSION_DEVICE_AUDIO_CAPTURE |
                                 CEF_MEDIA_PERMISSION_DEVICE_VIDEO_CAPTURE;
    if (!requested_permissions || (requested_permissions & ~devices)) {
        callback->Cancel();
        return true;
    }
    // Alloy's default is to deny silently, and --enable-media-stream would
    // allow every site. The host answers from the user's saved choice or asks.
    PendingPermission pending;
    pending.mediaRequested = requested_permissions;
    pending.media = callback;
    askPermission(browser, OriginOf(requesting_origin.ToString()),
                  PromptKindsForMedia(requested_permissions), pending);
    return true;
}

bool WebviewHandler::OnShowPermissionPrompt(
    CefRefPtr<CefBrowser> browser, uint64_t prompt_id,
    const CefString& requesting_origin, uint32_t requested_permissions,
    CefRefPtr<CefPermissionPromptCallback> callback) {
    CEF_REQUIRE_UI_THREAD();
    // With Alloy style the default is IGNORE. The host answers what it knows
    // and dismisses the rest.
    if (!requested_permissions) return false;
    PendingPermission pending;
    pending.prompt = callback;
    pending.promptId = prompt_id;
    askPermission(browser, OriginOf(requesting_origin.ToString()), requested_permissions, pending);
    return true;
}

void WebviewHandler::OnDismissPermissionPrompt(CefRefPtr<CefBrowser> browser,
                                               uint64_t prompt_id,
                                               cef_permission_request_result_t result) {
    CEF_REQUIRE_UI_THREAD();
    // Also called after our own answer; then nothing is pending any more.
    const int browserId = browser->GetIdentifier();
    for (auto it = pending_permissions_.begin(); it != pending_permissions_.end(); ++it) {
        if (it->second.prompt && it->second.promptId == prompt_id &&
            it->second.browserId == browserId) {
            const int id = it->first;
            pending_permissions_.erase(it);
            if (onPermissionDismissedEvent) onPermissionDismissedEvent(browserId, id);
            return;
        }
    }
}

void WebviewHandler::setSitePermission(const std::string& origin, uint32_t permissions, int value) {
    if (!CefCurrentlyOn(TID_UI)) {
        CefPostTask(TID_UI, base::BindOnce(&WebviewHandler::setSitePermission, this, origin, permissions, value));
        return;
    }
    static const std::pair<uint32_t, cef_content_setting_types_t> kSettings[] = {
        {CEF_PERMISSION_TYPE_CAMERA_STREAM, CEF_CONTENT_SETTING_TYPE_MEDIASTREAM_CAMERA},
        {CEF_PERMISSION_TYPE_MIC_STREAM, CEF_CONTENT_SETTING_TYPE_MEDIASTREAM_MIC},
        {CEF_PERMISSION_TYPE_CAMERA_PAN_TILT_ZOOM, CEF_CONTENT_SETTING_TYPE_CAMERA_PAN_TILT_ZOOM},
        {CEF_PERMISSION_TYPE_GEOLOCATION, CEF_CONTENT_SETTING_TYPE_GEOLOCATION},
        {CEF_PERMISSION_TYPE_CLIPBOARD, CEF_CONTENT_SETTING_TYPE_CLIPBOARD_READ_WRITE},
        {CEF_PERMISSION_TYPE_MIDI_SYSEX, CEF_CONTENT_SETTING_TYPE_MIDI_SYSEX},
        {CEF_PERMISSION_TYPE_MULTIPLE_DOWNLOADS, CEF_CONTENT_SETTING_TYPE_AUTOMATIC_DOWNLOADS},
        {CEF_PERMISSION_TYPE_WINDOW_MANAGEMENT, CEF_CONTENT_SETTING_TYPE_WINDOW_MANAGEMENT},
        {CEF_PERMISSION_TYPE_LOCAL_FONTS, CEF_CONTENT_SETTING_TYPE_LOCAL_FONTS},
        {CEF_PERMISSION_TYPE_IDLE_DETECTION, CEF_CONTENT_SETTING_TYPE_IDLE_DETECTION},
        {CEF_PERMISSION_TYPE_SENSORS, CEF_CONTENT_SETTING_TYPE_SENSORS},
        {CEF_PERMISSION_TYPE_LOCAL_NETWORK_ACCESS, CEF_CONTENT_SETTING_TYPE_LOCAL_NETWORK_ACCESS},
    };
    if (value != CEF_CONTENT_SETTING_VALUE_DEFAULT && value != CEF_CONTENT_SETTING_VALUE_ALLOW &&
        value != CEF_CONTENT_SETTING_VALUE_BLOCK) {
        return;
    }
    auto context = CefRequestContext::GetGlobalContext();
    if (!context) return;
    const CefString url(origin + "/");
    for (const auto& [kind, type] : kSettings) {
        if (permissions & kind) {
            context->SetContentSetting(url, url, type, static_cast<cef_content_setting_values_t>(value));
        }
    }
}

// ---- Screen sharing ----

void WebviewHandler::answerCapturePick(CefRefPtr<CefBrowser> browser, const CapturePick& pick,
                                       const std::string& sourceId, bool audio) {
    const int browserId = browser->GetIdentifier();
    if (!sourceId.empty()) {
        capture_grants_[browserId] = {pick.frameId,
                                      std::chrono::steady_clock::now() + kCaptureGrantLifetime};
        if (audio) audio_allowed_[browserId] = pick.frameId;
        else audio_allowed_.erase(browserId);
    }
    auto frame = browser->GetFrameByIdentifier(pick.frameId);
    if (!frame) return;
    CefRefPtr<CefProcessMessage> message = CefProcessMessage::Create(kCapturePickedMessage);
    auto args = message->GetArgumentList();
    args->SetInt(0, pick.requestId);
    args->SetString(1, sourceId);
    args->SetBool(2, audio);
    args->SetString(3, SurfaceOf(sourceId));
    frame->SendProcessMessage(PID_RENDERER, message);
}

void WebviewHandler::cancelCapturePick(int browserId) {
    auto it = capture_picks_.find(browserId);
    if (it == capture_picks_.end()) return;
    const CapturePick pick = it->second;
    capture_picks_.erase(it);
    auto browser = browser_map_.find(browserId);
    if (browser != browser_map_.end() && browser->second.browser) {
        answerCapturePick(browser->second.browser, pick, "", false);
    }
    if (onScreenShareCancelledEvent) onScreenShareCancelledEvent(browserId);
}

void WebviewHandler::respondScreenShare(int browserId, const std::string& sourceId, bool audio) {
    if (!CefCurrentlyOn(TID_UI)) {
        CefPostTask(TID_UI, base::BindOnce(&WebviewHandler::respondScreenShare, this, browserId, sourceId, audio));
        return;
    }
    auto it = capture_picks_.find(browserId);
    if (it == capture_picks_.end()) return;
    const CapturePick pick = it->second;
    capture_picks_.erase(it);
    auto browser = browser_map_.find(browserId);
    if (browser == browser_map_.end() || !browser->second.browser) return;
    const std::string id = ValidSourceId(sourceId) ? sourceId : "";
    answerCapturePick(browser->second.browser, pick, id, audio && pick.audioOffered && !id.empty());
}

void WebviewHandler::startSystemAudio(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame) {
    const int browserId = browser->GetIdentifier();
    const std::string frameId = frame->GetIdentifier().ToString();
    // Only after the user ticked "Also share system audio" for this frame.
    auto allowed = audio_allowed_.find(browserId);
    if (allowed == audio_allowed_.end() || allowed->second != frameId) return;
    audio_allowed_.erase(allowed);
    stopSystemAudio(browserId);

    auto session = std::make_shared<AudioSession>();
    session->id = next_audio_session_++;
    session->frameId = frameId;
    CefRefPtr<WebviewHandler> self(this);
    const int sessionId = session->id;
    session->capture = std::make_unique<SystemAudioCapture>(
        [self, browserId, sessionId](std::vector<int16_t> pcm) {
            CefPostTask(TID_UI, base::BindOnce(
                [](CefRefPtr<WebviewHandler> handler, int browser_id, int session_id,
                   std::vector<int16_t> samples) {
                    handler->sendAudioChunk(browser_id, session_id, std::move(samples));
                },
                self, browserId, sessionId, std::move(pcm)));
        });
    if (!session->capture->Start()) return;
    audio_sessions_[browserId] = session;
}

void WebviewHandler::sendAudioChunk(int browserId, int sessionId, std::vector<int16_t> pcm) {
    auto session = audio_sessions_.find(browserId);
    if (session == audio_sessions_.end() || session->second->id != sessionId) return;
    auto browser = browser_map_.find(browserId);
    CefRefPtr<CefFrame> frame;
    if (browser != browser_map_.end() && browser->second.browser) {
        frame = browser->second.browser->GetFrameByIdentifier(session->second->frameId);
    }
    if (!frame) {
        stopSystemAudio(browserId);
        return;
    }
    CefRefPtr<CefProcessMessage> message = CefProcessMessage::Create(kCaptureChunkMessage);
    message->GetArgumentList()->SetBinary(
        0, CefBinaryValue::Create(pcm.data(), pcm.size() * sizeof(int16_t)));
    frame->SendProcessMessage(PID_RENDERER, message);
}

void WebviewHandler::stopSystemAudio(int browserId) {
    auto session = audio_sessions_.find(browserId);
    if (session == audio_sessions_.end()) return;
    auto stopping = session->second;
    audio_sessions_.erase(session);
    if (stopping->capture) stopping->capture->Stop();
}

void WebviewHandler::forgetBrowserRequests(int browserId) {
    for (auto it = pending_permissions_.begin(); it != pending_permissions_.end();) {
        if (it->second.browserId == browserId) it = pending_permissions_.erase(it);
        else ++it;
    }
    for (auto it = pending_dialogs_.begin(); it != pending_dialogs_.end();) {
        if (it->second.browserId == browserId) it = pending_dialogs_.erase(it);
        else ++it;
    }
    capture_picks_.erase(browserId);
    capture_grants_.erase(browserId);
    audio_allowed_.erase(browserId);
    stopSystemAudio(browserId);
}

// ---- Page dialogs (alert, confirm, prompt, "Leave site?") ----

bool WebviewHandler::OnJSDialog(CefRefPtr<CefBrowser> browser,
                                const CefString& origin_url,
                                JSDialogType dialog_type,
                                const CefString& message_text,
                                const CefString& default_prompt_text,
                                CefRefPtr<CefJSDialogCallback> callback,
                                bool& suppress_message) {
    CEF_REQUIRE_UI_THREAD();
    if (!onJsDialogEvent) return false;
    const int id = next_dialog_id_++;
    pending_dialogs_[id] = {browser->GetIdentifier(), callback};
    onJsDialogEvent(browser->GetIdentifier(), id, static_cast<int>(dialog_type),
                    OriginOf(origin_url.ToString()), message_text.ToString(),
                    default_prompt_text.ToString(), false);
    return true;
}

bool WebviewHandler::OnBeforeUnloadDialog(CefRefPtr<CefBrowser> browser,
                                          const CefString& message_text,
                                          bool is_reload,
                                          CefRefPtr<CefJSDialogCallback> callback) {
    CEF_REQUIRE_UI_THREAD();
    if (!onJsDialogEvent) return false;
    const int id = next_dialog_id_++;
    pending_dialogs_[id] = {browser->GetIdentifier(), callback};
    auto main = browser->GetMainFrame();
    onJsDialogEvent(browser->GetIdentifier(), id, 3,
                    main ? OriginOf(main->GetURL().ToString()) : "",
                    message_text.ToString(), "", is_reload);
    return true;
}

void WebviewHandler::OnResetDialogState(CefRefPtr<CefBrowser> browser) {
    CEF_REQUIRE_UI_THREAD();
    // Navigation and the like cancel the page's open dialogs (CEF runs the
    // dropped callbacks as "cancel").
    const int browserId = browser->GetIdentifier();
    bool had = false;
    for (auto it = pending_dialogs_.begin(); it != pending_dialogs_.end();) {
        if (it->second.browserId == browserId) {
            it = pending_dialogs_.erase(it);
            had = true;
        } else {
            ++it;
        }
    }
    if (had && onJsDialogsClosedEvent) onJsDialogsClosedEvent(browserId);
}

void WebviewHandler::respondJsDialog(int requestId, bool ok, const std::string& text) {
    if (!CefCurrentlyOn(TID_UI)) {
        CefPostTask(TID_UI, base::BindOnce(&WebviewHandler::respondJsDialog, this, requestId, ok, text));
        return;
    }
    auto it = pending_dialogs_.find(requestId);
    if (it == pending_dialogs_.end()) return;
    auto callback = it->second.callback;
    pending_dialogs_.erase(it);
    if (callback) callback->Continue(ok, text);
}

bool WebviewHandler::OnProcessMessageReceived(
    CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
     CefProcessId source_process, CefRefPtr<CefProcessMessage> message)
{
	std::string message_name = message->GetName();
    if (message_name == kFocusedNodeChangedMessage)
    {
        bool editable = message->GetArgumentList()->GetBool(0);
        onFocusedNodeChangeMessage(browser->GetIdentifier(), editable);
        if (editable) {
            onImeCompositionRangeChangedMessage(browser->GetIdentifier(), message->GetArgumentList()->GetInt(1), message->GetArgumentList()->GetInt(2), message->GetArgumentList()->GetInt(3));
        }
    }
    else if(message_name == kJSCallCppFunctionMessage)
    {
        CefString fun_name = message->GetArgumentList()->GetString(0);
		CefString param = message->GetArgumentList()->GetString(1);
		int js_callback_id = message->GetArgumentList()->GetInt(2);

        if (fun_name.empty() || !(browser.get())) {
		    return false;
	    }

        onJavaScriptChannelMessage(
            fun_name,param,stringpatch::to_string(js_callback_id), browser->GetIdentifier(), frame->GetIdentifier().ToString());
    }
    else if (message_name == kPipSizeMessage) {
        auto it = browser_map_.find(browser->GetIdentifier());
        if (it == browser_map_.end()) return true;
        it->second.pip_width = message->GetArgumentList()->GetInt(0);
        it->second.pip_height = message->GetArgumentList()->GetInt(1);
        applyPipSize(browser->GetIdentifier());
        return true;
    }
    else if (message_name == kCapturePickMessage) {
        // 6browser patch: the page called getDisplayMedia (webview_app.cc).
        CEF_REQUIRE_UI_THREAD();
        auto args = message->GetArgumentList();
        const int browserId = browser->GetIdentifier();
        CapturePick pick;
        pick.frameId = frame->GetIdentifier().ToString();
        pick.requestId = args->GetInt(0);
        pick.audioOffered = args->GetBool(1) && systemAudioSupported();
        if (capture_picks_.count(browserId) || !onScreenShareEvent) {
            // One picker per tab.
            answerCapturePick(browser, pick, "", false);
        } else {
            capture_picks_[browserId] = pick;
            onScreenShareEvent(browserId, OriginOf(frame->GetURL().ToString()), pick.audioOffered);
        }
        return true;
    }
    else if (message_name == kCaptureAudioMessage) {
        CEF_REQUIRE_UI_THREAD();
        if (message->GetArgumentList()->GetBool(0)) {
            startSystemAudio(browser, frame);
        } else {
            auto session = audio_sessions_.find(browser->GetIdentifier());
            if (session != audio_sessions_.end() &&
                session->second->frameId == frame->GetIdentifier().ToString()) {
                stopSystemAudio(browser->GetIdentifier());
            }
        }
        return true;
    }
    else if(message_name == kEvaluateCallbackMessage){
        CefString callbackId = message->GetArgumentList()->GetString(0);
        CefRefPtr<CefValue> param = message->GetArgumentList()->GetValue(1);

        if(!callbackId.empty()){
            auto it = js_callbacks_.find(callbackId.ToString());
            if(it != js_callbacks_.end()){
                it->second(param);
                js_callbacks_.erase(it);
            }
        }
    }
    return false;
}

// ---- 6browser patch: downloads ----
#include <filesystem>
#ifdef _WIN32
#include <shlobj.h>
#endif

static std::filesystem::path UniquePath(std::filesystem::path p) {
    std::error_code ec;
    if (!std::filesystem::exists(p, ec)) return p;
    const auto stem = p.stem().wstring();
    const auto ext = p.extension().wstring();
    for (int i = 1; i < 10000; i++) {
        auto candidate = p.parent_path() / (stem + L" (" + std::to_wstring(i) + L")" + ext);
        if (!std::filesystem::exists(candidate, ec)) return candidate;
    }
    return p;
}

bool WebviewHandler::OnBeforeDownload(CefRefPtr<CefBrowser> browser,
                                      CefRefPtr<CefDownloadItem> download_item,
                                      const CefString& suggested_name,
                                      CefRefPtr<CefBeforeDownloadCallback> callback) {
#ifdef _WIN32
    PWSTR dir = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &dir)) && dir) {
        // Strip any directory part from the server-suggested name.
        std::filesystem::path name = std::filesystem::path(suggested_name.ToWString()).filename();
        if (name.empty()) name = L"download";
        std::filesystem::path target = UniquePath(std::filesystem::path(dir) / name);
        CoTaskMemFree(dir);
        callback->Continue(CefString(target.wstring()), false);
        return true;
    }
#endif
    // Other platforms (not yet handled natively): let CEF ask the user.
    callback->Continue(CefString(), true);
    return true;
}

void WebviewHandler::OnDownloadUpdated(CefRefPtr<CefBrowser> browser,
                                       CefRefPtr<CefDownloadItem> download_item,
                                       CefRefPtr<CefDownloadItemCallback> callback) {
    if (!onDownloadEvent) return;
    int state = 0;
    if (download_item->IsComplete()) state = 1;
    else if (download_item->IsCanceled() || download_item->IsInterrupted()) state = 2;
    onDownloadEvent(static_cast<int>(download_item->GetId()),
                    download_item->GetURL().ToString(),
                    download_item->GetFullPath().ToString(),
                    download_item->GetReceivedBytes(),
                    download_item->GetTotalBytes(),
                    state,
                    isIncognito(browser->GetIdentifier()));
}

void WebviewHandler::OnTitleChange(CefRefPtr<CefBrowser> browser,
                                  const CefString& title) {
    //todo: title change
    if(onTitleChangedEvent) {
        onTitleChangedEvent(browser->GetIdentifier(), title);
    }
}

void WebviewHandler::OnAddressChange(CefRefPtr<CefBrowser> browser,
                             CefRefPtr<CefFrame> frame,
                     const CefString& url) {
    if(onUrlChangedEvent) {
        onUrlChangedEvent(browser->GetIdentifier(), url);
    }
}

bool WebviewHandler::OnCursorChange(CefRefPtr<CefBrowser> browser,
                            CefCursorHandle cursor,
                            cef_cursor_type_t type,
                            const CefCursorInfo& custom_cursor_info){
    if(onCursorChangedEvent) {
        onCursorChangedEvent(browser->GetIdentifier(), type);
        return true;
    }
    return false;
}

bool WebviewHandler::OnTooltip(CefRefPtr<CefBrowser> browser, CefString& text) {
    if(onTooltipEvent) {
        onTooltipEvent(browser->GetIdentifier(), text);
        return true;
    }
    return false;
}

bool WebviewHandler::OnConsoleMessage(CefRefPtr<CefBrowser> browser,
                                      cef_log_severity_t level,
                                      const CefString& message,
                                      const CefString& source,
                                      int line){
    if(onConsoleMessageEvent){
        onConsoleMessageEvent(browser->GetIdentifier(), level, message, source, line);
    }
    return false;
}

void WebviewHandler::OnAfterCreated(CefRefPtr<CefBrowser> browser) {
    CEF_REQUIRE_UI_THREAD();
    if (!browser->IsPopup()) {
        browser_map_.emplace(browser->GetIdentifier(), browser_info());
        browser_map_[browser->GetIdentifier()].browser = browser;
    }
}

bool WebviewHandler::DoClose(CefRefPtr<CefBrowser> browser) {
    CEF_REQUIRE_UI_THREAD();    
    // Allow the close. For windowed browsers this will result in the OS close
    // event being sent.
    return false;
}

void WebviewHandler::OnBeforeClose(CefRefPtr<CefBrowser> browser) {
    CEF_REQUIRE_UI_THREAD();
    forgetBrowserRequests(browser->GetIdentifier());
}

// ---- 6browser patch: Document Picture-in-Picture windows ----

namespace {
#if defined(OS_WIN)
// Content area (pixels) for a |width| x |height| DIP window in the bottom-right
// corner of the monitor that shows |near_window|. Like Chrome, at most 80% of
// the screen.
RECT PipContentRect(HWND near_window, int width, int height) {
    MONITORINFO monitor = {sizeof(monitor)};
    GetMonitorInfoW(MonitorFromWindow(near_window, MONITOR_DEFAULTTOPRIMARY), &monitor);
    const RECT& work = monitor.rcWork;
    UINT dpi = near_window ? GetDpiForWindow(near_window) : 0;
    if (!dpi) dpi = 96;
    const LONG w = (std::min)(static_cast<LONG>(MulDiv(width, dpi, 96)),
                              (work.right - work.left) * 8 / 10);
    const LONG h = (std::min)(static_cast<LONG>(MulDiv(height, dpi, 96)),
                              (work.bottom - work.top) * 8 / 10);
    const LONG margin = MulDiv(16, dpi, 96);
    RECT rect;
    rect.right = work.right - margin;
    rect.bottom = work.bottom - margin;
    rect.left = rect.right - w;
    rect.top = rect.bottom - h;
    return rect;
}

void ResizePipContent(HWND window, int width, int height) {
    RECT rect = PipContentRect(window, width, height);
    AdjustWindowRectExForDpi(&rect, static_cast<DWORD>(GetWindowLongPtrW(window, GWL_STYLE)), FALSE,
                             static_cast<DWORD>(GetWindowLongPtrW(window, GWL_EXSTYLE)),
                             GetDpiForWindow(window));
    SetWindowPos(window, HWND_TOPMOST, rect.left, rect.top, rect.right - rect.left,
                 rect.bottom - rect.top, SWP_NOACTIVATE);
}

// Dress CEF's plain popup as Chrome's PiP window: a dark title bar with the
// site's name and only a close button.
void StylePipWindow(HWND window, const std::string& opener_url) {
    CefURLParts parts;
    if (CefParseURL(opener_url, parts)) {
        SetWindowTextW(window, CefString(&parts.host).ToWString().c_str());
    }
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(window, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    const COLORREF caption = RGB(0x20, 0x21, 0x24);
    DwmSetWindowAttribute(window, 35 /* DWMWA_CAPTION_COLOR, Windows 11 */, &caption, sizeof(caption));
    // IDI_APP_ICON of the runner.
    if (HANDLE icon = LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(101), IMAGE_ICON,
                                 GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
                                 LR_SHARED)) {
        SendMessageW(window, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(icon));
    }
    SetWindowLongPtrW(window, GWL_STYLE, GetWindowLongPtrW(window, GWL_STYLE) &
                                             ~static_cast<LONG_PTR>(WS_MINIMIZEBOX | WS_MAXIMIZEBOX));
    SetWindowPos(window, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}
#endif

class PipClient : public CefClient, public CefLifeSpanHandler, public CefDisplayHandler {
public:
    PipClient(CefRefPtr<WebviewHandler> handler, int opener_id)
        : handler_(handler), opener_id_(opener_id) {}

    CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
    CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }

    void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
        handler_->pipOpened(opener_id_, browser);
    }
    void OnBeforeClose(CefRefPtr<CefBrowser> browser) override {
        handler_->pipClosed(opener_id_, browser);
    }
    // Links in the window open as tabs, like the page's own.
    bool OnBeforePopup(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, int popup_id,
                       const CefString& target_url, const CefString& target_frame_name,
                       CefLifeSpanHandler::WindowOpenDisposition target_disposition,
                       bool user_gesture, const CefPopupFeatures& popupFeatures,
                       CefWindowInfo& windowInfo, CefRefPtr<CefClient>& client,
                       CefBrowserSettings& settings, CefRefPtr<CefDictionaryValue>& extra_info,
                       bool* no_javascript_access) override {
        handler_->pipLink(opener_id_, target_url, target_disposition, user_gesture);
        return true;
    }
#if defined(OS_WIN)
    // window.resizeTo() / resizeBy() in the window.
    bool OnContentsBoundsChange(CefRefPtr<CefBrowser> browser, const CefRect& bounds) override {
        HWND window = GetAncestor(browser->GetHost()->GetWindowHandle(), GA_ROOT);
        if (!window || bounds.width <= 0 || bounds.height <= 0) return false;
        ResizePipContent(window, bounds.width, bounds.height);
        return true;
    }
#endif

private:
    CefRefPtr<WebviewHandler> handler_;
    const int opener_id_;
    IMPLEMENT_REFCOUNTING(PipClient);
};
}  // namespace

void WebviewHandler::pipOpened(int openerId, CefRefPtr<CefBrowser> pip) {
    auto it = browser_map_.find(openerId);
    if (it == browser_map_.end() || !it->second.browser) return;
    it->second.pip = pip;
#if defined(OS_WIN)
    if (HWND window = GetAncestor(pip->GetHost()->GetWindowHandle(), GA_ROOT)) {
        auto main = it->second.browser->GetMainFrame();
        StylePipWindow(window, main ? main->GetURL().ToString() : "");
    }
#endif
    applyPipSize(openerId);
    if (!it->second.host_visible) it->second.browser->GetHost()->WasHidden(false);
}

void WebviewHandler::pipClosed(int openerId, CefRefPtr<CefBrowser> pip) {
    auto it = browser_map_.find(openerId);
    // A page that opens a second window closes the first one.
    if (it == browser_map_.end() || !it->second.pip || !it->second.pip->IsSame(pip)) return;
    it->second.pip = nullptr;
    if (!it->second.host_visible && it->second.browser) {
        it->second.browser->GetHost()->WasHidden(true);
    }
}

void WebviewHandler::pipLink(int openerId, const CefString& url, int disposition, bool user_gesture) {
    auto it = browser_map_.find(openerId);
    if (it != browser_map_.end() && it->second.browser) {
        openInNewTab(it->second.browser, url, disposition, user_gesture);
    }
}

// For a window made before the page's size arrived.
void WebviewHandler::applyPipSize(int openerId) {
    auto it = browser_map_.find(openerId);
    if (it == browser_map_.end()) return;
    browser_info& info = it->second;
    if (!info.pip || !info.pip_unsized || info.pip_width <= 0) return;
#if defined(OS_WIN)
    if (HWND window = GetAncestor(info.pip->GetHost()->GetWindowHandle(), GA_ROOT)) {
        ResizePipContent(window, info.pip_width, info.pip_height);
    }
#endif
    info.pip_unsized = false;
    info.pip_width = info.pip_height = 0;
}

bool WebviewHandler::OnBeforePopup(CefRefPtr<CefBrowser> browser,
                                  CefRefPtr<CefFrame> frame,
                                  int popup_id,
                                  const CefString& target_url,
                                  const CefString& target_frame_name,
                                  CefLifeSpanHandler::WindowOpenDisposition target_disposition,
                                  bool user_gesture,
                                  const CefPopupFeatures& popupFeatures,
                                  CefWindowInfo& windowInfo,
                                  CefRefPtr<CefClient>& client,
                                  CefBrowserSettings& settings,
                                  CefRefPtr<CefDictionaryValue>& extra_info,
                                  bool* no_javascript_access) {
    // 6browser patch: Document Picture-in-Picture (e.g. Google Meet's "Open
    // picture-in-picture") must get its own popup. Cancelling it, as done for
    // ordinary popups below, crashes the browser process inside libcef. It is
    // a native always-on-top window; its own client keeps it out of our
    // off-screen browser bookkeeping.
    if (target_disposition == CEF_WOD_NEW_PICTURE_IN_PICTURE) {
        client = new PipClient(this, browser->GetIdentifier());
        int width = 480;
        int height = 270;
        auto it = browser_map_.find(browser->GetIdentifier());
        if (it != browser_map_.end()) {
            // The page's size normally arrives first (see kPipSizeMessage);
            // otherwise pipOpened or the message itself applies it.
            browser_info& info = it->second;
            info.pip_unsized = info.pip_width <= 0;
            if (!info.pip_unsized) {
                width = info.pip_width;
                height = info.pip_height;
                info.pip_width = info.pip_height = 0;
            }
        }
#if defined(OS_WIN)
        // Off-screen browsers have no native video PiP, so this window also
        // hosts <video> PiP (see the shim in webview_app.cc). Make it behave
        // like Chrome's: always on top, in the bottom-right corner of the
        // monitor that shows the app.
        const RECT content = PipContentRect(browser->GetHost()->GetWindowHandle(), width, height);
        windowInfo.bounds.x = content.left;
        windowInfo.bounds.y = content.top;
        windowInfo.bounds.width = content.right - content.left;
        windowInfo.bounds.height = content.bottom - content.top;
        windowInfo.ex_style |= WS_EX_TOPMOST;
#endif
        return false;
    }
    // 6browser patch: target=_blank links, window.open and Ctrl/middle clicks
    // become tabs in the host, as in Chrome. Without a user gesture it is an
    // unrequested popup, which Chrome's popup blocker drops too.
    openInNewTab(browser, target_url, target_disposition, user_gesture);
    return true;
}

// 6browser patch: browser shortcuts the page did not use (Ctrl+F outside
// Google Docs, Ctrl+K outside Slack) run in the host, as in Chrome.
bool WebviewHandler::OnKeyEvent(CefRefPtr<CefBrowser> browser,
                                const CefKeyEvent& event,
                                CefEventHandle os_event) {
    if (event.type == KEYEVENT_RAWKEYDOWN && onUnhandledKeyEvent) {
        onUnhandledKeyEvent(browser->GetIdentifier(), event.windows_key_code,
                            static_cast<int>(event.modifiers));
    }
    return false;
}

bool WebviewHandler::OnOpenURLFromTab(CefRefPtr<CefBrowser> browser,
                                      CefRefPtr<CefFrame> frame,
                                      const CefString& target_url,
                                      CefRequestHandler::WindowOpenDisposition target_disposition,
                                      bool user_gesture) {
    switch (target_disposition) {
        case CEF_WOD_NEW_FOREGROUND_TAB:
        case CEF_WOD_NEW_BACKGROUND_TAB:
        case CEF_WOD_NEW_POPUP:
        case CEF_WOD_NEW_WINDOW:
            openInNewTab(browser, target_url, target_disposition, user_gesture);
            return true;
        default:
            return false;
    }
}

namespace {
// Schemes Chromium loads itself. Any other scheme belongs to an app on the
// computer (mailto:, tg:, zoommtg:...), which Chromium cannot open.
bool IsExternalLink(const std::string& url) {
    static const char* const kWebSchemes[] = {
        "http", "https", "file", "data", "blob", "filesystem", "about",
        "javascript", "ws", "wss", "chrome", "chrome-extension",
        "chrome-untrusted", "chrome-error", "chrome-search", "devtools",
        "view-source", "isolated-app",
    };
    const size_t colon = url.find(':');
    if (colon == 0 || colon == std::string::npos) return false;
    std::string scheme = url.substr(0, colon);
    for (char& c : scheme) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        const bool valid = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                           c == '+' || c == '-' || c == '.';
        if (!valid) return false;
    }
    for (const char* web : kWebSchemes) {
        if (scheme == web) return false;
    }
    return true;
}
}  // namespace

bool WebviewHandler::OnBeforeBrowse(CefRefPtr<CefBrowser> browser,
                                    CefRefPtr<CefFrame> frame,
                                    CefRefPtr<CefRequest> request,
                                    bool user_gesture,
                                    bool is_redirect) {
    const std::string url = request->GetURL().ToString();
    if (!IsExternalLink(url)) return false;
    // Cancelling keeps the page as it is, as in Chrome. A typed (or
    // bookmarked) link was not asked for by the page on screen.
    const bool typed = (request->GetTransitionType() & TT_SOURCE_MASK) == TT_EXPLICIT;
    offerExternalLink(browser, url, typed ? "" : frame->GetURL().ToString());
    return true;
}

// Like Chrome, a page gets one external link until the user next clicks or
// types, so a script cannot keep launching apps or prompts.
void WebviewHandler::offerExternalLink(CefRefPtr<CefBrowser> browser, const std::string& url,
                                       const std::string& source) {
    auto it = browser_map_.find(browser->GetIdentifier());
    if (it == browser_map_.end() || !it->second.external_link_allowed) return;
    it->second.external_link_allowed = false;
    if (onExternalLinkEvent) onExternalLinkEvent(browser->GetIdentifier(), url, source);
}

void WebviewHandler::openInNewTab(CefRefPtr<CefBrowser> browser, const CefString& url,
                                  int disposition, bool user_gesture) {
    const std::string target = url.ToString();
    if (!user_gesture || target.empty()) return;
    // target=_blank links to apps would leave an empty tab behind.
    if (IsExternalLink(target)) {
        auto main = browser->GetMainFrame();
        offerExternalLink(browser, target, main ? main->GetURL().ToString() : "");
        return;
    }
    if (onNewWindowEvent) {
        onNewWindowEvent(browser->GetIdentifier(), target, disposition);
    } else {
        loadUrl(browser->GetIdentifier(), target);
    }
}

void WebviewHandler::OnRenderProcessTerminated(CefRefPtr<CefBrowser> browser,
                                               TerminationStatus status,
                                               int error_code,
                                               const CefString& error_string) {
    CEF_REQUIRE_UI_THREAD();
    auto it = browser_map_.find(browser->GetIdentifier());
    if (it == browser_map_.end()) return;
    // A crashed renderer leaves a frozen frame. Reload once; if the page
    // crashes again soon, show an error page instead of looping.
    const auto now = std::chrono::steady_clock::now();
    const bool recent = it->second.last_crash.time_since_epoch().count() != 0 &&
                        now - it->second.last_crash < std::chrono::seconds(30);
    it->second.last_crash = now;
    if (!recent) {
        browser->Reload();
        return;
    }
    const std::string html =
        "<!doctype html><meta charset=utf-8><title>Page crashed</title>"
        "<style>body{font:15px system-ui,sans-serif;color:#1d1d1f;display:grid;"
        "place-items:center;height:100vh;margin:0}div{text-align:center}"
        "h1{font-size:22px;font-weight:600;margin:0 0 8px}p{color:#6e6e73;margin:0}"
        "@media(prefers-color-scheme:dark){body{background:#1c1c1e;color:#f5f5f7}"
        "p{color:#a1a1a6}}</style><div><h1>This page crashed</h1>"
        "<p>Go back, or try the page again later.</p></div>";
    browser->GetMainFrame()->LoadURL("data:text/html;charset=utf-8," +
                                     CefURIEncode(html, false).ToString());
}

void WebviewHandler::OnTakeFocus(CefRefPtr<CefBrowser> browser, bool next)
{
    executeJavaScript(browser->GetIdentifier(), "document.activeElement.blur()");
}

bool WebviewHandler::OnSetFocus(CefRefPtr<CefBrowser> browser, FocusSource source)
{
    return false;
}

void WebviewHandler::OnGotFocus(CefRefPtr<CefBrowser> browser)
{
}

void WebviewHandler::OnLoadError(CefRefPtr<CefBrowser> browser,
                                CefRefPtr<CefFrame> frame,
                                ErrorCode errorCode,
                                const CefString& errorText,
                                const CefString& failedUrl) {
    CEF_REQUIRE_UI_THREAD();

    // 6browser patch: upstream replaced the failed frame with its own data:
    // URI page here. Chromium already commits its own error page (with Reload
    // and the failed URL kept in history and the address bar), and loading a
    // new URL over it could also cancel a navigation that was about to
    // recover, such as the HTTPS-Upgrades fallback to http://.
}

void WebviewHandler::OnLoadStart(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                                 CefLoadHandler::TransitionType transition_type) {
    // 6browser patch: a page that goes away ends its screen share requests
    // and its system audio.
    const int browserId = browser->GetIdentifier();
    auto session = audio_sessions_.find(browserId);
    if (session != audio_sessions_.end() &&
        (frame->IsMain() || session->second->frameId == frame->GetIdentifier().ToString())) {
        stopSystemAudio(browserId);
    }
    if (frame->IsMain()) {
        cancelCapturePick(browserId);
        capture_grants_.erase(browserId);
        audio_allowed_.erase(browserId);
    }
}

// 6browser patch: the host's load start/end follow the whole tab, as the
// spinner in Chrome does: from the moment a navigation starts (before the
// server answers, so Stop works) until every frame is done. OnLoadStart and
// OnLoadEnd fire per frame and only after commit, which made the spinner
// flicker with iframes and ads.
void WebviewHandler::OnLoadingStateChange(CefRefPtr<CefBrowser> browser,
                                          bool isLoading,
                                          bool canGoBack,
                                          bool canGoForward) {
    const std::string url = browser->GetMainFrame() ? browser->GetMainFrame()->GetURL().ToString() : "";
    if (isLoading) {
        if (onLoadStart) onLoadStart(browser->GetIdentifier(), url);
    } else {
        if (onLoadEnd) onLoadEnd(browser->GetIdentifier(), url);
    }
}

void WebviewHandler::OnLoadEnd(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                               int httpStatusCode) {
    // 6browser patch: this (Alloy, off-screen) engine has no extension support
    // and Chrome's Web Store install API crashes the browser process inside
    // libcef. The API is added by Chrome's bindings after the page context is
    // created, so remove it once the Web Store page has loaded.
    if (frame->IsMain()) reportZoom(browser);
    const std::string loaded = frame->GetURL().ToString();
    if (loaded.rfind("https://chromewebstore.google.com/", 0) == 0 ||
        loaded.rfind("https://chrome.google.com/webstore", 0) == 0) {
        frame->ExecuteJavaScript(
            "try{if(window.chrome){delete chrome.webstorePrivate;}}catch(e){}",
            frame->GetURL(), 0);
    }
}

void WebviewHandler::CloseAllBrowsers(bool force_close) {
    if (browser_map_.empty()){
        return;
    }
    
    for (auto& it : browser_map_){
        it.second.browser->GetHost()->CloseBrowser(force_close);
        it.second.browser = nullptr;
    }
    browser_map_.clear();
}

void WebviewHandler::closeBrowser(int browserId)
{
    if (!CefCurrentlyOn(TID_UI)) {
        CefPostTask(TID_UI, base::BindOnce(&WebviewHandler::closeBrowser, this, browserId));
        return;
    }
    if (focused_browser_id_ == browserId) focused_browser_id_ = 0;
    forgetBrowserRequests(browserId);
    auto it = browser_map_.find(browserId);
    if(it != browser_map_.end()){
        it->second.browser->GetHost()->CloseBrowser(true);
        it->second.browser = nullptr;
        browser_map_.erase(it);
    }
    // 6browser patch: drop the incognito session once its last browser is gone.
    m_incognitoBrowsers.erase(browserId);
    if (m_incognitoBrowsers.empty()) m_incognitoContext = nullptr;
}

void WebviewHandler::createBrowser(std::string url, std::function<void(int)> callback, bool incognito)
{
#ifndef OS_MAC
    if(!CefCurrentlyOn(TID_UI)) {
		CefPostTask(TID_UI, base::BindOnce(&WebviewHandler::createBrowser, this, url, callback, incognito));
		return;
	}
#endif
    CefBrowserSettings browser_settings ;
    // Capped at 60 by CEF; ignored entirely when external begin frame drives the
    // frames (GPU path below). Kept for the software fallback path.
    browser_settings.windowless_frame_rate = 60;
    CefWindowInfo window_info;
    window_info.SetAsWindowless(0);
#ifdef WEBVIEW_CEF_GPU_TEXTURE
    // Enable GPU shared-texture rendering: CEF delivers frames via
    // OnAcceleratedPaint (a D3D11 shared texture on Windows, an IOSurface on
    // macOS) instead of the software OnPaint CPU buffer. Requires the GPU to be
    // left enabled (see WebviewApp).
    window_info.shared_texture_enabled = true;
    // Drive frame production ourselves so the rate can follow the display's
    // refresh (>60 Hz) instead of being capped at windowless_frame_rate. The
    // platform layer ticks SendExternalBeginFrame on each vblank — Windows from
    // an IDXGIOutput vblank wait, macOS from a CVDisplayLink.
    window_info.external_begin_frame_enabled = true;
#endif
    CefRefPtr<CefRequestContext> request_context;  // null = the default (persistent) profile
    if (incognito) {
        if (!m_incognitoContext) {
            // Empty cache_path = in-memory context: nothing is written to disk.
            m_incognitoContext = CefRequestContext::CreateContext(CefRequestContextSettings(), nullptr);
        }
        request_context = m_incognitoContext;
    }
    auto created = CefBrowserHost::CreateBrowserSync(window_info, this, url, browser_settings, nullptr, request_context);
    if (incognito) {
        m_incognitoBrowsers.insert(created->GetIdentifier());
        m_privateIds.insert(created->GetIdentifier());
    }
    callback(created->GetIdentifier());
#ifdef WEBVIEW_CEF_GPU_TEXTURE
    // The GPU shared-texture path is the only render path on this build (no
    // OnPaint fallback). If no accelerated frame arrives shortly, the GPU
    // compositor likely can't export a shared texture — warn so a black webview
    // isn't silent.
    CefPostDelayedTask(TID_UI, base::BindOnce(&WebviewHandler::warnIfNoAcceleratedFrame, this), 5000);
#endif
}

void WebviewHandler::warnIfNoAcceleratedFrame() {
#ifdef WEBVIEW_CEF_GPU_TEXTURE
    if (!received_accelerated_frame_ && !gpu_warning_logged_) {
        gpu_warning_logged_ = true;
        fprintf(stderr,
                "[webview_cef] WARNING: no GPU accelerated-paint frame after 5s. "
                "This build renders the webview only via the GPU shared-texture "
                "path; if it appears black, the GPU compositor may be unavailable "
                "(headless, VM, software GL, or a crashed GPU process).\n");
        fflush(stderr);
    }
#endif
}

void WebviewHandler::sendExternalBeginFrame() {
#ifdef WEBVIEW_CEF_GPU_TEXTURE
    if (!CefCurrentlyOn(TID_UI)) {
        CefPostTask(TID_UI, base::BindOnce(&WebviewHandler::sendExternalBeginFrame, this));
        return;
    }
    for (auto& kv : browser_map_) {
        if (kv.second.browser && kv.second.browser->GetHost()) {
            kv.second.browser->GetHost()->SendExternalBeginFrame();
        }
    }
#endif
}

// 6browser patch: |deltaX|/|deltaY| are the distance to scroll in view
// coordinates (DIP), positive scrolls right/down. Fractions are kept per
// browser so slow trackpad and smooth-wheel input is not rounded away.
void WebviewHandler::sendScrollEvent(int browserId, int x, int y, double deltaX, double deltaY, int modifiers) {
    if (!CefCurrentlyOn(TID_UI)) {
        CefPostTask(TID_UI, base::BindOnce(&WebviewHandler::sendScrollEvent, this, browserId, x, y, deltaX, deltaY, modifiers));
        return;
    }
    auto it = browser_map_.find(browserId);
    if (it == browser_map_.end() || !it->second.browser) return;
    auto& info = it->second;
    info.scroll_rest_x += deltaX;
    info.scroll_rest_y += deltaY;

    // Chromium scrolls content up/left for positive deltas.
    int sendX, sendY;
#ifdef _WIN32
    // CEF reads Windows deltas as wheel units (WHEEL_DELTA a notch) and turns
    // them into pixels with the system's lines/chars per notch, truncating;
    // invert that so the page moves by exactly the requested distance.
    UINT lines = 3, chars = 1;
    SystemParametersInfo(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
    SystemParametersInfo(SPI_GETWHEELSCROLLCHARS, 0, &chars, 0);
    if (lines == 0 || lines == WHEEL_PAGESCROLL) lines = 3;
    if (chars == 0) chars = 1;
    const double pxPerUnitY = lines * (100.0 / 3.0) / WHEEL_DELTA;
    const double pxPerUnitX = chars * (100.0 / 3.0) / WHEEL_DELTA;
    sendX = static_cast<int>(std::lround(-info.scroll_rest_x / pxPerUnitX));
    sendY = static_cast<int>(std::lround(-info.scroll_rest_y / pxPerUnitY));
    // What CEF will actually scroll for these units (same float math as
    // CefBrowserPlatformDelegateNativeWin::GetUiWheelEventOffset).
    const int movedX = static_cast<int>(float(sendX) / WHEEL_DELTA * static_cast<float>(chars) * (100.0f / 3.0f));
    const int movedY = static_cast<int>(float(sendY) / WHEEL_DELTA * static_cast<float>(lines) * (100.0f / 3.0f));
    info.scroll_rest_x += movedX;
    info.scroll_rest_y += movedY;
    if (movedX == 0) sendX = 0;
    if (movedY == 0) sendY = 0;
#else
    sendX = static_cast<int>(-info.scroll_rest_x);
    sendY = static_cast<int>(-info.scroll_rest_y);
    info.scroll_rest_x += sendX;
    info.scroll_rest_y += sendY;
#endif
    if (sendX == 0 && sendY == 0) return;

    CefMouseEvent ev;
    ev.x = x;
    ev.y = y;
    ev.modifiers = static_cast<uint32_t>(modifiers);
    info.browser->GetHost()->SendMouseWheelEvent(ev, sendX, sendY);
    // Ctrl+wheel zooms the page (unless the page handles it); the zoom
    // indicator only learns about it from here.
    if (modifiers & EVENTFLAG_CONTROL_DOWN) {
        CefPostDelayedTask(TID_UI, base::BindOnce(&WebviewHandler::reportZoomFor, this, browserId), 120);
    }
}

void WebviewHandler::setVisible(int browserId, bool visible) {
    if (!CefCurrentlyOn(TID_UI)) {
        CefPostTask(TID_UI, base::BindOnce(&WebviewHandler::setVisible, this, browserId, visible));
        return;
    }
    auto it = browser_map_.find(browserId);
    if (it == browser_map_.end() || !it->second.browser) return;
    it->second.host_visible = visible;
    // 6browser patch: a hidden page stops rendering, and with it what the page
    // draws into its Picture-in-Picture window (a Google Meet call). Chrome
    // keeps painting such a tab too; pipClosed hides it later.
    if (!visible && it->second.pip) return;
    auto host = it->second.browser->GetHost();
    host->WasHidden(!visible);
    if (visible) host->Invalidate(PET_VIEW);
}

void WebviewHandler::reportZoomFor(int browserId) {
    auto it = browser_map_.find(browserId);
    if (it != browser_map_.end() && it->second.browser) reportZoom(it->second.browser);
}

void WebviewHandler::changeSize(int browserId, float a_dpi, int w, int h)
{
    if (!CefCurrentlyOn(TID_UI)) {
        CefPostTask(TID_UI, base::BindOnce(&WebviewHandler::changeSize, this, browserId, a_dpi, w, h));
        return;
    }
    auto it = browser_map_.find(browserId);
    if (it != browser_map_.end() && it->second.browser) {
        const bool scaleChanged = it->second.dpi != a_dpi;
        it->second.dpi = a_dpi;
        it->second.width = w;
        it->second.height = h;
        // 6browser patch: moving to a monitor with another scale keeps the
        // logical size, so only this makes the page re-render sharply.
        if (scaleChanged) it->second.browser->GetHost()->NotifyScreenInfoChanged();
        it->second.browser->GetHost()->WasResized();
    }
}

// 6browser patch: input runs on the CEF UI thread (browser_map_ belongs to
// it), carries the modifier keys (Ctrl+click opens a new tab, Shift+click
// extends a selection) and the click count (double-click selects a word).
void WebviewHandler::cursorClick(int browserId, int x, int y, bool up, int button, int clickCount, int modifiers)
{
    if (!CefCurrentlyOn(TID_UI)) {
        CefPostTask(TID_UI, base::BindOnce(&WebviewHandler::cursorClick, this, browserId, x, y, up, button, clickCount, modifiers));
        return;
    }
    auto it = browser_map_.find(browserId);
    if (it == browser_map_.end() || !it->second.browser) return;
    auto host = it->second.browser->GetHost();
    if (!up) it->second.external_link_allowed = true;
    CefMouseEvent ev;
    ev.x = x;
    ev.y = y;
    clickCount = clickCount < 1 ? 1 : clickCount;
    if (button == MBT_RIGHT || button == MBT_MIDDLE) {
        ev.modifiers = modifiers | (button == MBT_RIGHT ? EVENTFLAG_RIGHT_MOUSE_BUTTON : EVENTFLAG_MIDDLE_MOUSE_BUTTON);
        host->SendMouseClickEvent(ev, static_cast<CefBrowserHost::MouseButtonType>(button), up, clickCount);
        return;
    }
    ev.modifiers = modifiers | EVENTFLAG_LEFT_MOUSE_BUTTON;
    it->second.left_button_down = !up;
    if (up && it->second.is_dragging) {
        host->DragTargetDrop(ev);
        host->DragSourceEndedAt(x, y, DRAG_OPERATION_MOVE);
        host->DragSourceSystemDragEnded();
        it->second.is_dragging = false;
    } else {
        host->SendMouseClickEvent(ev, CefBrowserHost::MouseButtonType::MBT_LEFT, up, clickCount);
    }
}

void WebviewHandler::cursorMove(int browserId, int x , int y, bool dragging, int modifiers)
{
    if (!CefCurrentlyOn(TID_UI)) {
        CefPostTask(TID_UI, base::BindOnce(&WebviewHandler::cursorMove, this, browserId, x, y, dragging, modifiers));
        return;
    }
    auto it = browser_map_.find(browserId);
    if (it == browser_map_.end() || !it->second.browser) return;
    CefMouseEvent ev;
    ev.x = x;
    ev.y = y;
    ev.modifiers = modifiers | (dragging ? EVENTFLAG_LEFT_MOUSE_BUTTON : 0);
    if(it->second.is_dragging && dragging) {
        it->second.browser->GetHost()->DragTargetDragOver(ev, DRAG_OPERATION_EVERY);
    } else {
        it->second.browser->GetHost()->SendMouseMoveEvent(ev, false);
    }
}

// The pointer left the view: hover effects and tooltips end, as in Chrome.
void WebviewHandler::cursorLeave(int browserId, int x, int y)
{
    if (!CefCurrentlyOn(TID_UI)) {
        CefPostTask(TID_UI, base::BindOnce(&WebviewHandler::cursorLeave, this, browserId, x, y));
        return;
    }
    auto it = browser_map_.find(browserId);
    if (it == browser_map_.end() || !it->second.browser || it->second.is_dragging) return;
    CefMouseEvent ev;
    ev.x = x;
    ev.y = y;
    it->second.browser->GetHost()->SendMouseMoveEvent(ev, true);
}

// A press the host lost (Flutter cancelled the pointer): end it without
// dropping anything.
void WebviewHandler::cursorCancel(int browserId, int x, int y, int button)
{
    if (!CefCurrentlyOn(TID_UI)) {
        CefPostTask(TID_UI, base::BindOnce(&WebviewHandler::cursorCancel, this, browserId, x, y, button));
        return;
    }
    auto it = browser_map_.find(browserId);
    if (it == browser_map_.end() || !it->second.browser) return;
    auto host = it->second.browser->GetHost();
    if (it->second.is_dragging) {
        host->DragTargetDragLeave();
        host->DragSourceEndedAt(x, y, DRAG_OPERATION_NONE);
        host->DragSourceSystemDragEnded();
        it->second.is_dragging = false;
        return;
    }
    cursorClick(browserId, x, y, true, button, 1, 0);
}

bool WebviewHandler::StartDragging(CefRefPtr<CefBrowser> browser,
                                  CefRefPtr<CefDragData> drag_data,
                                  DragOperationsMask allowed_ops,
                                  int x,
                                  int y){
    auto it = browser_map_.find(browser->GetIdentifier());
    // 6browser patch: a quick flick can be released before the renderer asks
    // to start the drag; starting it then left the page stuck in a drag.
    if (it == browser_map_.end() || !it->second.browser || !it->second.browser->IsSame(browser) ||
        !it->second.left_button_down) {
        return false;
    }
    {
        CefMouseEvent ev;
        ev.x = x;
        ev.y = y;
        ev.modifiers = EVENTFLAG_LEFT_MOUSE_BUTTON;
        it->second.browser->GetHost()->DragTargetDragEnter(drag_data, ev, DRAG_OPERATION_EVERY);
        it->second.is_dragging = true;
    }
    return true;
}

void WebviewHandler::OnImeCompositionRangeChanged(CefRefPtr<CefBrowser> browser, const CefRange &selection_range, const CefRenderHandler::RectList &character_bounds)
{
    CEF_REQUIRE_UI_THREAD();
    auto it = browser_map_.find(browser->GetIdentifier());
    if(it == browser_map_.end() || !it->second.browser.get() || browser->IsPopup()) {
        return;
    }
    if (!character_bounds.empty()) {
        if (it->second.is_ime_commit) {
            auto lastCharacter = character_bounds.back();
            it->second.prev_ime_position = lastCharacter;
            onImeCompositionRangeChangedMessage(browser->GetIdentifier(), lastCharacter.x + lastCharacter.width, lastCharacter.y + lastCharacter.height, lastCharacter.height);
            it->second.is_ime_commit = false;
        }
        else
        {
            auto firstCharacter = character_bounds.front();
            if (firstCharacter != it->second.prev_ime_position) {
                it->second.prev_ime_position = firstCharacter;
                onImeCompositionRangeChangedMessage(browser->GetIdentifier(), firstCharacter.x, firstCharacter.y + firstCharacter.height, firstCharacter.height);
            }
        }
    }
}

void WebviewHandler::sendKeyEvent(CefKeyEvent& ev)
{
    if (!CefCurrentlyOn(TID_UI)) {
        CefKeyEvent copy = ev;
        CefPostTask(TID_UI, base::BindOnce([](CefRefPtr<WebviewHandler> self, CefKeyEvent e) {
            self->sendKeyEvent(e);
        }, CefRefPtr<WebviewHandler>(this), copy));
        return;
    }
    auto browser = getFocusedBrowser();
    if (!browser.get()) {
        return;
    }
    if (ev.type == KEYEVENT_RAWKEYDOWN || ev.type == KEYEVENT_KEYDOWN) {
        auto it = browser_map_.find(browser->GetIdentifier());
        if (it != browser_map_.end()) it->second.external_link_allowed = true;
    }
    browser->GetHost()->SendKeyEvent(ev);
}

void WebviewHandler::loadUrl(int browserId, std::string url)
{
    auto it = browser_map_.find(browserId);
    if (it != browser_map_.end()) {
        it->second.browser->GetMainFrame()->LoadURL(url);
    }
}

void WebviewHandler::goForward(int browserId) {
    auto it = browser_map_.find(browserId);
    if (it != browser_map_.end()) {
        it->second.browser->GetMainFrame()->GetBrowser()->GoForward();
    }
}

void WebviewHandler::goBack(int browserId) {
    auto it = browser_map_.find(browserId);
    if (it != browser_map_.end()) {
        it->second.browser->GetMainFrame()->GetBrowser()->GoBack();
    }
}

void WebviewHandler::reload(int browserId) {
    auto it = browser_map_.find(browserId);
    if (it != browser_map_.end()) {
        it->second.browser->GetMainFrame()->GetBrowser()->Reload();
    }
}

void WebviewHandler::openDevTools(int browserId) {
    auto it = browser_map_.find(browserId);
    if (it != browser_map_.end()) {
        CefWindowInfo windowInfo;
#ifdef OS_WIN
        windowInfo.SetAsPopup(nullptr, "DevTools");
#endif
        it->second.browser->GetHost()->ShowDevTools(windowInfo, this, CefBrowserSettings(), CefPoint());
    }
}

void WebviewHandler::inspectElementAt(int browserId, int x, int y) {
    auto it = browser_map_.find(browserId);
    if (it != browser_map_.end()) {
        CefWindowInfo windowInfo;
#ifdef OS_WIN
        windowInfo.SetAsPopup(nullptr, "DevTools");
#endif
        it->second.browser->GetHost()->ShowDevTools(windowInfo, this, CefBrowserSettings(), CefPoint(x, y));
    }
}

void WebviewHandler::editCommand(int browserId, const std::string& command) {
    auto it = browser_map_.find(browserId);
    if (it == browser_map_.end()) return;
    CefRefPtr<CefFrame> frame = it->second.browser->GetFocusedFrame();
    if (!frame) frame = it->second.browser->GetMainFrame();
    if (command == "undo") frame->Undo();
    else if (command == "redo") frame->Redo();
    else if (command == "cut") frame->Cut();
    else if (command == "copy") frame->Copy();
    else if (command == "paste") frame->Paste();
    else if (command == "delete") frame->Delete();
    else if (command == "selectAll") frame->SelectAll();
}

void WebviewHandler::stopLoad(int browserId) {
    auto it = browser_map_.find(browserId);
    if (it != browser_map_.end()) it->second.browser->StopLoad();
}

void WebviewHandler::reloadIgnoreCache(int browserId) {
    auto it = browser_map_.find(browserId);
    if (it != browser_map_.end()) it->second.browser->ReloadIgnoreCache();
}

void WebviewHandler::zoom(int browserId, int command) {
    if (!CefCurrentlyOn(TID_UI)) {
        CefPostTask(TID_UI, base::BindOnce(&WebviewHandler::zoom, this, browserId, command));
        return;
    }
    auto it = browser_map_.find(browserId);
    if (it == browser_map_.end()) return;
    auto host = it->second.browser->GetHost();
    host->Zoom(command < 0 ? CEF_ZOOM_COMMAND_OUT
               : command > 0 ? CEF_ZOOM_COMMAND_IN
                             : CEF_ZOOM_COMMAND_RESET);
    reportZoom(it->second.browser);
}

// Chromium keeps zoom per site, so the level can also change on navigation.
void WebviewHandler::reportZoom(CefRefPtr<CefBrowser> browser) {
    if (onZoomChangedEvent) {
        onZoomChangedEvent(browser->GetIdentifier(), browser->GetHost()->GetZoomLevel());
    }
}

void WebviewHandler::find(int browserId, const std::string& text, bool forward, bool matchCase, bool findNext) {
    auto it = browser_map_.find(browserId);
    if (it != browser_map_.end()) it->second.browser->GetHost()->Find(text, forward, matchCase, findNext);
}

void WebviewHandler::stopFinding(int browserId, bool clearSelection) {
    auto it = browser_map_.find(browserId);
    if (it != browser_map_.end()) it->second.browser->GetHost()->StopFinding(clearSelection);
}

void WebviewHandler::print(int browserId) {
    auto it = browser_map_.find(browserId);
    if (it != browser_map_.end()) it->second.browser->GetHost()->Print();
}

void WebviewHandler::OnFindResult(CefRefPtr<CefBrowser> browser, int identifier, int count,
                                  const CefRect& selectionRect, int activeMatchOrdinal, bool finalUpdate) {
    if (onFindResultEvent) onFindResultEvent(browser->GetIdentifier(), count, activeMatchOrdinal, finalUpdate);
}

void WebviewHandler::startDownload(int browserId, const std::string& url) {
    auto it = browser_map_.find(browserId);
    if (it != browser_map_.end()) {
        it->second.browser->GetHost()->StartDownload(url);
    }
}

void WebviewHandler::OnBeforeContextMenu(CefRefPtr<CefBrowser> browser,
                                         CefRefPtr<CefFrame> frame,
                                         CefRefPtr<CefContextMenuParams> params,
                                         CefRefPtr<CefMenuModel> model) {
    // DevTools windows share this client; leave their native menu alone.
    if (browser_map_.find(browser->GetIdentifier()) == browser_map_.end()) return;
    // Off-screen rendering cannot show the native menu, so hand the details
    // to the host and show nothing here.
    model->Clear();
    if (!onContextMenuEvent) return;
    context_menu_info info;
    info.x = params->GetXCoord();
    info.y = params->GetYCoord();
    info.typeFlags = static_cast<int>(params->GetTypeFlags());
    info.mediaType = static_cast<int>(params->GetMediaType());
    info.editFlags = static_cast<int>(params->GetEditStateFlags());
    info.linkUrl = params->GetLinkUrl().ToString();
    info.srcUrl = params->GetSourceUrl().ToString();
    info.pageUrl = params->GetPageUrl().ToString();
    info.selectionText = params->GetSelectionText().ToString();
    info.canGoBack = browser->CanGoBack();
    info.canGoForward = browser->CanGoForward();
    onContextMenuEvent(browser->GetIdentifier(), info);
}

void WebviewHandler::imeSetComposition(int browserId, std::string text)
{
    auto it = browser_map_.find(browserId);
    if (it==browser_map_.end() || !it->second.browser.get()) {
        return;
    }

    CefString cTextStr = CefString(text);

    std::vector<CefCompositionUnderline> underlines;
    cef_composition_underline_t underline = {};
    underline.range.from = 0;
    underline.range.to = static_cast<int>(0 + cTextStr.length());
    underline.color = ColorUNDERLINE;
    underline.background_color = ColorBKCOLOR;
    underline.thick = 0;
    underline.style = CEF_CUS_DOT;
    underlines.push_back(underline);

    // Keeps the caret at the end of the composition
    auto selection_range_end = static_cast<int>(0 + cTextStr.length());
    // Keep the caret at the end of the composition (matches cefclient).
    CefRange selection_range = CefRange(selection_range_end, selection_range_end);
    it->second.browser->GetHost()->ImeSetComposition(cTextStr, underlines, CefRange(UINT32_MAX, UINT32_MAX), selection_range);
}

void WebviewHandler::imeCommitText(int browserId, std::string text)
{
    auto it = browser_map_.find(browserId);
    if (it==browser_map_.end() || !it->second.browser.get()) {
        return;
    }

    CefString cTextStr = CefString(text);
    it->second.is_ime_commit = true;

    std::vector<CefCompositionUnderline> underlines;
    auto selection_range_end = static_cast<int>(0 + cTextStr.length());
    CefRange selection_range = CefRange(selection_range_end, selection_range_end);
    // Establish the composition on all platforms before committing so the commit
    // has a live composition to replace (previously skipped on Windows).
    it->second.browser->GetHost()->ImeSetComposition(cTextStr, underlines, CefRange(UINT32_MAX, UINT32_MAX), selection_range);
    it->second.browser->GetHost()->ImeCommitText(cTextStr, CefRange(UINT32_MAX, UINT32_MAX), 0);

}

void WebviewHandler::setClientFocus(int browserId, bool focus)
{
    if (!CefCurrentlyOn(TID_UI)) {
        CefPostTask(TID_UI, base::BindOnce(&WebviewHandler::setClientFocus, this, browserId, focus));
        return;
    }
    if (focus) {
        focused_browser_id_ = browserId;
    } else if (focused_browser_id_ == browserId) {
        focused_browser_id_ = 0;
    }
    auto it = browser_map_.find(browserId);
    if (it==browser_map_.end() || !it->second.browser.get()) {
        return;
    }
    it->second.wants_focus = focus;
    if (focus) {
        // Re-arm the first-frame re-assert (handles a SetFocus that lands before
        // the browser is render/input-ready under external_begin_frame).
        it->second.focus_reasserted = false;
    }
    it->second.browser->GetHost()->SetFocus(focus);
}

CefRefPtr<CefBrowser> WebviewHandler::getFocusedBrowser()
{
    auto it = browser_map_.find(focused_browser_id_);
    return it == browser_map_.end() ? nullptr : it->second.browser;
}

void WebviewHandler::imeSetCompositionNative(const std::wstring& text, int cursor)
{
    if (!CefCurrentlyOn(TID_UI)) {
        CefPostTask(TID_UI, base::BindOnce(&WebviewHandler::imeSetCompositionNative, this, text, cursor));
        return;
    }
    auto browser = getFocusedBrowser();
    if (!browser.get()) {
        return;
    }
    CefString cTextStr;
    cTextStr.FromWString(text);

    std::vector<CefCompositionUnderline> underlines;
    cef_composition_underline_t underline = {};
    underline.range.from = 0;
    underline.range.to = static_cast<int>(cTextStr.length());
    underline.color = ColorUNDERLINE;
    underline.background_color = ColorBKCOLOR;
    underline.thick = 0;
    underline.style = CEF_CUS_DOT;
    underlines.push_back(underline);

    const int len = static_cast<int>(cTextStr.length());
    const int caret = (cursor < 0 || cursor > len) ? len : cursor;
    CefRange selection_range(caret, caret);
    browser->GetHost()->ImeSetComposition(cTextStr, underlines,
        CefRange(UINT32_MAX, UINT32_MAX), selection_range);
}

void WebviewHandler::imeCommitTextNative(const std::wstring& text)
{
    if (!CefCurrentlyOn(TID_UI)) {
        CefPostTask(TID_UI, base::BindOnce(&WebviewHandler::imeCommitTextNative, this, text));
        return;
    }
    auto browser = getFocusedBrowser();
    if (!browser.get()) {
        return;
    }
    CefString cTextStr;
    cTextStr.FromWString(text);
    browser->GetHost()->ImeCommitText(cTextStr, CefRange(UINT32_MAX, UINT32_MAX), 0);
}

void WebviewHandler::imeFinishComposition()
{
    if (!CefCurrentlyOn(TID_UI)) {
        CefPostTask(TID_UI, base::BindOnce(&WebviewHandler::imeFinishComposition, this));
        return;
    }
    auto browser = getFocusedBrowser();
    if (!browser.get()) {
        return;
    }
    browser->GetHost()->ImeFinishComposingText(false);
}

void WebviewHandler::imeCancelComposition()
{
    if (!CefCurrentlyOn(TID_UI)) {
        CefPostTask(TID_UI, base::BindOnce(&WebviewHandler::imeCancelComposition, this));
        return;
    }
    auto browser = getFocusedBrowser();
    if (browser.get()) browser->GetHost()->ImeCancelComposition();
}

void WebviewHandler::setCookie(const std::string& domain, const std::string& key, const std::string& value){
    CefRefPtr<CefCookieManager> manager = CefCookieManager::GetGlobalManager(nullptr);
    if(manager){
        CefCookie cookie;
		CefString(&cookie.path).FromASCII("/");
		CefString(&cookie.name).FromString(key.c_str());
		CefString(&cookie.value).FromString(value.c_str());

		if (!domain.empty()) {
			CefString(&cookie.domain).FromString(domain.c_str());
		}

		cookie.httponly = true;
		cookie.secure = false;
		std::string httpDomain = "https://" + domain + "/cookiestorage";
		manager->SetCookie(httpDomain, cookie, nullptr);
    }
}

void WebviewHandler::deleteCookie(const std::string& domain, const std::string& key)
{
    CefRefPtr<CefCookieManager> manager = CefCookieManager::GetGlobalManager(nullptr);
    if (manager) {
        std::string httpDomain = "https://" + domain + "/cookiestorage";
        manager->DeleteCookies(httpDomain, key, nullptr);
    }
}

void WebviewHandler::visitAllCookies(std::function<void(std::map<std::string, std::map<std::string, std::string>>)> callback){
    CefRefPtr<CefCookieManager> manager = CefCookieManager::GetGlobalManager(nullptr);
    if (!manager)
	{
		return;
	}

    CefRefPtr<WebviewCookieVisitor> cookieVisitor = new WebviewCookieVisitor();
    cookieVisitor->setOnVisitComplete(callback);

    manager->VisitAllCookies(cookieVisitor);
}

void WebviewHandler::visitUrlCookies(const std::string& domain, const bool& isHttpOnly, std::function<void(std::map<std::string, std::map<std::string, std::string>>)> callback){
    CefRefPtr<CefCookieManager> manager = CefCookieManager::GetGlobalManager(nullptr);
    if (!manager)
	{
		return;
	}

    CefRefPtr<WebviewCookieVisitor> cookieVisitor = new WebviewCookieVisitor();
    cookieVisitor->setOnVisitComplete(callback);

    std::string httpDomain = "https://" + domain + "/cookiestorage";

    manager->VisitUrlCookies(httpDomain, isHttpOnly, cookieVisitor);
}

void WebviewHandler::setJavaScriptChannels(int browserId, const std::vector<std::string> channels)
{
    std::string extensionCode = "try{";
    for(auto& channel : channels)
    {
        extensionCode += channel;
        extensionCode += " = (e,r) => {external.JavaScriptChannel('";
        extensionCode += channel;
        extensionCode += "',e,r)};";
    }
    extensionCode += "}catch(e){console.log(e);}";
    executeJavaScript(browserId, extensionCode);
}

void WebviewHandler::sendJavaScriptChannelCallBack(const bool error, const std::string result, const std::string callbackId, const int browserId, const std::string frameId)
{
    CefRefPtr<CefProcessMessage> message = CefProcessMessage::Create(kExecuteJsCallbackMessage);
    CefRefPtr<CefListValue> args = message->GetArgumentList();
    args->SetInt(0, atoi(callbackId.c_str()));
    args->SetBool(1, error);
    args->SetString(2, result);
    auto bit = browser_map_.find(browserId);
    if(bit != browser_map_.end()){
        int64_t frameIdInt = atoll(frameId.c_str());

        CefRefPtr<CefFrame> frame = bit->second.browser->GetMainFrame();

        // CefFrame::GetIdentifier() returns a string identifier in current CEF
        // (since CEF 122) on every platform.
        bool identifierMatch = std::stoll(frame->GetIdentifier().ToString()) == frameIdInt;
        if (identifierMatch)
        {
            frame->SendProcessMessage(PID_RENDERER, message);
        }
    }
}

static std::string GetCallbackId()
{
    auto time = std::chrono::time_point_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now());
	time_t timestamp = time.time_since_epoch().count();
    return std::to_string(timestamp);
} 

void WebviewHandler::executeJavaScript(int browserId, const std::string code, std::function<void(CefRefPtr<CefValue>)> callback)
{
    if(!code.empty())
    {
        auto bit = browser_map_.find(browserId);
        if(bit != browser_map_.end() && bit->second.browser.get()){
            CefRefPtr<CefFrame> frame = bit->second.browser->GetMainFrame();
            if (frame)
            {
                std::string finalCode = code;
                if(callback != nullptr){
                    std::string callbackId = GetCallbackId();

                    finalCode = "external.EvaluateCallback('";
                    finalCode += callbackId;
                    finalCode += "',(function(){return ";
                    finalCode += code;
                    finalCode += "})());";
                    js_callbacks_[callbackId] = callback;
                }
			    frame->ExecuteJavaScript(finalCode, frame->GetURL(), 0);
            }
        }
    }
}

void WebviewHandler::GetViewRect(CefRefPtr<CefBrowser> browser, CefRect &rect) {
    CEF_REQUIRE_UI_THREAD();
    rect.x = rect.y = 0;
    rect.width = rect.height = 1;  // CEF requires a non-empty rectangle
    auto it = browser_map_.find(browser->GetIdentifier());
    if(it == browser_map_.end() || !it->second.browser.get() || browser->IsPopup()) {
        return;
    }
    
    if (it->second.width < 1) {
        rect.width = 1;
    } else {
        rect.width = it->second.width;
    }
    
    if (it->second.height < 1) {
        rect.height = 1;
    } else {
        rect.height = it->second.height;
    }
}

bool WebviewHandler::GetScreenInfo(CefRefPtr<CefBrowser> browser, CefScreenInfo& screen_info) {
    //todo: hi dpi support
    auto it = browser_map_.find(browser->GetIdentifier());
    screen_info.device_scale_factor = it == browser_map_.end() ? 1.0f : it->second.dpi;
    return false;
}

void WebviewHandler::OnPopupShow(CefRefPtr<CefBrowser> browser, bool show) {
    auto it = browser_map_.find(browser->GetIdentifier());
    if (it == browser_map_.end()) return;
    it->second.popup_visible = show;
    if (!show) {
        it->second.popup_rect = CefRect();
        if (onPopupHiddenCallback) onPopupHiddenCallback(browser->GetIdentifier());
    }
}

void WebviewHandler::OnPopupSize(CefRefPtr<CefBrowser> browser, const CefRect& rect) {
    auto it = browser_map_.find(browser->GetIdentifier());
    if (it != browser_map_.end()) it->second.popup_rect = rect;
}

void WebviewHandler::OnPaint(CefRefPtr<CefBrowser> browser, CefRenderHandler::PaintElementType type,
                            const CefRenderHandler::RectList &dirtyRects, const void *buffer, int w, int h) {
    // 6browser patch: popup widgets are only drawn on the GPU path; never let
    // one replace the page.
    if (type != PET_VIEW) return;
    if (!browser->IsPopup() && onPaintCallback != nullptr) {
        onPaintCallback(browser->GetIdentifier(), buffer, w, h);
    }
}

void WebviewHandler::OnAcceleratedPaint(CefRefPtr<CefBrowser> browser, CefRenderHandler::PaintElementType type,
                            const CefRenderHandler::RectList &dirtyRects, const CefAcceleratedPaintInfo &info) {
#ifdef WEBVIEW_CEF_GPU_TEXTURE
    if (type == PET_POPUP) {
        // 6browser patch: drawn over the page by the renderer.
        auto it = browser_map_.find(browser->GetIdentifier());
        if (it == browser_map_.end() || !it->second.popup_visible || !onAcceleratedPopupCallback) return;
#ifdef __APPLE__
        const void* popupTexture = reinterpret_cast<const void*>(info.shared_texture_io_surface);
#else
        const void* popupTexture = reinterpret_cast<const void*>(info.shared_texture_handle);
#endif
        const float dpi = it->second.dpi;
        onAcceleratedPopupCallback(browser->GetIdentifier(), popupTexture,
                                   static_cast<int32_t>(std::lround(it->second.popup_rect.x * dpi)),
                                   static_cast<int32_t>(std::lround(it->second.popup_rect.y * dpi)));
        return;
    }
    if (!browser->IsPopup() && onAcceleratedPaintCallback != nullptr) {
        received_accelerated_frame_ = true;
        int w = 0, h = 0;
        auto it = browser_map_.find(browser->GetIdentifier());
        if (it != browser_map_.end()) {
            w = it->second.width;
            h = it->second.height;
            // A produced frame means the browser is render/input-ready. With
            // external_begin_frame a SetFocus issued right after creation can be
            // dropped (the browser wasn't ready yet), which left the webview
            // unable to receive keyboard input until the window was re-focused.
            // Re-apply the requested focus once, now that frames are flowing.
            if (it->second.wants_focus && !it->second.focus_reasserted) {
                it->second.focus_reasserted = true;
                it->second.browser->GetHost()->SetFocus(true);
            }
        }
        // The shared texture is pool-owned and only valid for the duration of
        // this callback. On Windows it is a HANDLE (open with
        // ID3D11Device1::OpenSharedResource1); on macOS it is an IOSurfaceRef.
        // The platform renderer wraps/copies it before returning.
#ifdef __APPLE__
        const void* sharedTexture = reinterpret_cast<const void*>(info.shared_texture_io_surface);
#else
        const void* sharedTexture = reinterpret_cast<const void*>(info.shared_texture_handle);
#endif
        onAcceleratedPaintCallback(browser->GetIdentifier(), sharedTexture,
                                   w, h, static_cast<int>(info.format));
    }
#endif
}
