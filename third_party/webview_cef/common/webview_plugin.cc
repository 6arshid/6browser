#include "webview_plugin.h"

#ifdef OS_MAC
#include <include/wrapper/cef_library_loader.h>
#endif

#include <math.h>
#include <memory>
#include <thread>
#include <iostream>
#include <unordered_map>
#include <vector>
#include <filesystem>
#include <mutex>
#ifdef _WIN32
#include <shlobj.h>
#endif

namespace webview_cef {
	CefMainArgs mainArgs;
	CefRefPtr<WebviewApp> app;
	CefString userAgent;
	// 6browser patch: the browser profile's data folder (UTF-8), set from
	// Dart before "init". Empty: the default folder below.
	std::string cachePath;
	bool isCefInitialized = false;
	// 6browser patch: our ends of the private DevTools pipe (see startCEF) and
	// where replies go. Replies are read on their own thread.
	std::mutex devToolsMutex;
	std::function<void(const std::string&)> devToolsSink;
#ifdef _WIN32
	HANDLE devToolsWrite = nullptr;

	void readDevToolsReplies(HANDLE pipe) {
		std::string pending;
		char buffer[16384];
		DWORD read = 0;
		while (ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr) && read > 0) {
			pending.append(buffer, read);
			size_t end;
			// Chromium ends every message with a NUL byte.
			while ((end = pending.find('\0')) != std::string::npos) {
				std::string message = pending.substr(0, end);
				pending.erase(0, end + 1);
				std::lock_guard<std::mutex> lock(devToolsMutex);
				if (devToolsSink) devToolsSink(message);
			}
		}
		CloseHandle(pipe);
	}
#endif
#ifdef OS_MAC
	std::string g_macSubprocessPath;
	std::string g_macFrameworkDirPath;
	std::string g_macMainBundlePath;

	void setMacCEFPaths(const std::string& subprocessPath,
	                    const std::string& frameworkDirPath,
	                    const std::string& mainBundlePath) {
		g_macSubprocessPath = subprocessPath;
		g_macFrameworkDirPath = frameworkDirPath;
		g_macMainBundlePath = mainBundlePath;
	}
#endif

	WebviewPlugin::WebviewPlugin() {
		m_handler = new WebviewHandler();
        }

    WebviewPlugin::~WebviewPlugin() {
		uninitCallback();
		m_handler->CloseAllBrowsers(true);
		m_handler = nullptr;
		std::lock_guard<std::mutex> lock(m_renderersMutex);
		m_renderers.clear();
	}

	std::shared_ptr<WebviewTexture> WebviewPlugin::rendererFor(int browserId) {
		std::lock_guard<std::mutex> lock(m_renderersMutex);
		auto it = m_renderers.find(browserId);
		return it == m_renderers.end() ? nullptr : it->second;
	}

	std::vector<std::pair<int, std::shared_ptr<WebviewTexture>>> WebviewPlugin::renderersSnapshot() {
		std::lock_guard<std::mutex> lock(m_renderersMutex);
		std::vector<std::pair<int, std::shared_ptr<WebviewTexture>>> all;
		for (auto& kv : m_renderers) {
			if (kv.second) all.emplace_back(kv.first, kv.second);
		}
		return all;
	}

	void WebviewPlugin::initCallback() {
		if (!m_init)
		{
			m_handler->onPaintCallback = [=, this](int browserId, const void* buffer, int32_t width, int32_t height) {
				if (auto renderer = rendererFor(browserId)) {
					renderer->onFrame(buffer, width, height);
				}
			};

			m_handler->onAcceleratedPaintCallback = [=, this](int browserId, const void* sharedHandle, int32_t width, int32_t height, int32_t format) {
				if (auto renderer = rendererFor(browserId)) {
					renderer->onAcceleratedFrame(sharedHandle, width, height, format);
				}
			};

			m_handler->onAcceleratedPopupCallback = [=, this](int browserId, const void* sharedHandle, int32_t x, int32_t y) {
				if (auto renderer = rendererFor(browserId)) {
					renderer->onAcceleratedPopup(sharedHandle, x, y);
				}
			};

			m_handler->onPopupHiddenCallback = [=, this](int browserId) {
				if (auto renderer = rendererFor(browserId)) {
					renderer->hidePopup();
				}
			};

			m_handler->onTooltipEvent = [=, this](int browserId, std::string text) {
				if (m_invokeFunc) {
					WValue* bId = webview_value_new_int(browserId);
					WValue* wText = webview_value_new_string(const_cast<char*>(text.c_str()));
					WValue* retMap = webview_value_new_map();
					webview_value_set_string(retMap, "browserId", bId);
					webview_value_set_string(retMap, "text", wText);
					m_invokeFunc("onTooltip", retMap);
					webview_value_unref(bId);
					webview_value_unref(wText);
					webview_value_unref(retMap);
				}
			};

			m_handler->onCursorChangedEvent = [=, this](int browserId, int type) {
				if(m_invokeFunc){
					WValue* bId = webview_value_new_int(browserId);
					WValue* wType = webview_value_new_int(type);
					WValue* retMap = webview_value_new_map();
					webview_value_set_string(retMap, "browserId", bId);
					webview_value_set_string(retMap, "type", wType);
					m_invokeFunc("onCursorChanged", retMap);
					webview_value_unref(bId);
					webview_value_unref(wType);
					webview_value_unref(retMap);
				}
			};

			m_handler->onConsoleMessageEvent = [=, this](int browserId, int level, std::string message, std::string source, int line){
				if(m_invokeFunc){
					WValue* bId = webview_value_new_int(browserId);
					WValue* wLevel = webview_value_new_int(level);
					WValue* wMessage = webview_value_new_string(const_cast<char*>(message.c_str()));
					WValue* wSource = webview_value_new_string(const_cast<char*>(source.c_str()));
					WValue* wLine = webview_value_new_int(line);
					WValue* retMap = webview_value_new_map();
					webview_value_set_string(retMap, "browserId", bId);
					webview_value_set_string(retMap, "level", wLevel);
					webview_value_set_string(retMap, "message", wMessage);
					webview_value_set_string(retMap, "source", wSource);
					webview_value_set_string(retMap, "line", wLine);
					m_invokeFunc("onConsoleMessage", retMap);
					webview_value_unref(bId);
					webview_value_unref(wLevel);
					webview_value_unref(wMessage);
					webview_value_unref(wSource);
					webview_value_unref(wLine);
					webview_value_unref(retMap);
				}
			};

			m_handler->onUrlChangedEvent = [=, this](int browserId, std::string url)
			{
				if (m_invokeFunc)
				{
					WValue* bId = webview_value_new_int(browserId);
					WValue* wUrl = webview_value_new_string(const_cast<char*>(url.c_str()));
					WValue* retMap = webview_value_new_map();
					webview_value_set_string(retMap, "browserId", bId);
					webview_value_set_string(retMap, "url", wUrl);
					m_invokeFunc("urlChanged", retMap);
					webview_value_unref(bId);
					webview_value_unref(wUrl);
					webview_value_unref(retMap);
				}
			};

			m_handler->onTitleChangedEvent = [=, this](int browserId, std::string title)
			{
				if (m_invokeFunc)
				{
					WValue* bId = webview_value_new_int(browserId);
					WValue* wTitle = webview_value_new_string(const_cast<char*>(title.c_str()));
					WValue* retMap = webview_value_new_map();
					webview_value_set_string(retMap, "browserId", bId);
					webview_value_set_string(retMap, "title", wTitle);
					m_invokeFunc("titleChanged", retMap);
					webview_value_unref(bId);
					webview_value_unref(wTitle);
					webview_value_unref(retMap);
				}
			};

			m_handler->onDownloadEvent = [=, this](int id, std::string url, std::string path, int64_t received, int64_t total, int state, bool incognito)
			{
				if (m_invokeFunc)
				{
					WValue* wId = webview_value_new_int(id);
					WValue* wUrl = webview_value_new_string(const_cast<char*>(url.c_str()));
					WValue* wPath = webview_value_new_string(const_cast<char*>(path.c_str()));
					WValue* wRecv = webview_value_new_int(received);
					WValue* wTotal = webview_value_new_int(total);
					WValue* wState = webview_value_new_int(state);
					WValue* wIncognito = webview_value_new_int(incognito ? 1 : 0);
					WValue* retMap = webview_value_new_map();
					webview_value_set_string(retMap, "id", wId);
					webview_value_set_string(retMap, "url", wUrl);
					webview_value_set_string(retMap, "path", wPath);
					webview_value_set_string(retMap, "received", wRecv);
					webview_value_set_string(retMap, "total", wTotal);
					webview_value_set_string(retMap, "state", wState);
					webview_value_set_string(retMap, "incognito", wIncognito);
					m_invokeFunc("downloadUpdated", retMap);
					webview_value_unref(wId);
					webview_value_unref(wUrl);
					webview_value_unref(wPath);
					webview_value_unref(wRecv);
					webview_value_unref(wTotal);
					webview_value_unref(wState);
					webview_value_unref(wIncognito);
					webview_value_unref(retMap);
				}
			};

			m_handler->onJavaScriptChannelMessage = [=, this](std::string channelName, std::string message, std::string callbackId, int browserId, std::string frameId)
			{
				if (m_invokeFunc)
				{
					WValue* retMap = webview_value_new_map();
					WValue* channel = webview_value_new_string(const_cast<char*>(channelName.c_str()));
					WValue* msg = webview_value_new_string(const_cast<char*>(message.c_str()));
					WValue* cbId = webview_value_new_string(const_cast<char*>(callbackId.c_str()));
					WValue* bId = webview_value_new_int(browserId);
					WValue* fId = webview_value_new_string(const_cast<char*>(frameId.c_str()));
					webview_value_set_string(retMap, "channel", channel);
					webview_value_set_string(retMap, "message", msg);
					webview_value_set_string(retMap, "callbackId", cbId);
					webview_value_set_string(retMap, "browserId", bId);
					webview_value_set_string(retMap, "frameId", fId);
					m_invokeFunc("javascriptChannelMessage", retMap);
					webview_value_unref(retMap);
					webview_value_unref(channel);
					webview_value_unref(msg);
					webview_value_unref(cbId);
					webview_value_unref(bId);
					webview_value_unref(fId);
				}
			};

			m_handler->onFocusedNodeChangeMessage = [=, this](int nBrowserId, bool bEditable)
			{
				// Track editable focus per browser so the platform layer can route
				// raw character keys to the OS IME while a web input is focused
				// (the IME/delta path handles text). Focus moving to a new node
				// also ends any prior composition for that browser.
				if (auto renderer = rendererFor(nBrowserId)) {
					renderer->editableFocused = bEditable;
					renderer->composing = false;
				}
				if (m_invokeFunc)
				{
					WValue* bId = webview_value_new_int(int64_t(nBrowserId));
					WValue* editable = webview_value_new_bool(bEditable);
					WValue* retMap = webview_value_new_map();
					webview_value_set_string(retMap, "browserId", bId);
					webview_value_set_string(retMap, "editable", editable);
					m_invokeFunc("onFocusedNodeChangeMessage", retMap);
					webview_value_unref(bId);
					webview_value_unref(editable);
					webview_value_unref(retMap);
				}
			};

			m_handler->onImeCompositionRangeChangedMessage = [=, this](int nBrowserId, int32_t x, int32_t y, int32_t height)
			{
				if (m_invokeFunc)
				{
					WValue* bId = webview_value_new_int(nBrowserId);
					WValue* retMap = webview_value_new_map();
					WValue* xValue = webview_value_new_int(x);
					WValue* yValue = webview_value_new_int(y);
					WValue* hValue = webview_value_new_int(height);
					webview_value_set_string(retMap, "browserId", bId);
					webview_value_set_string(retMap, "x", xValue);
					webview_value_set_string(retMap, "y", yValue);
					webview_value_set_string(retMap, "height", hValue);
					m_invokeFunc("onImeCompositionRangeChangedMessage", retMap);
					webview_value_unref(bId);
					webview_value_unref(xValue);
					webview_value_unref(yValue);
					webview_value_unref(hValue);
					webview_value_unref(retMap);
				}
			};


            m_handler->onLoadStart = [=, this](int nBrowserId, std::string urlId)
            {
                if (m_invokeFunc)
                {
                    WValue* bId = webview_value_new_int(nBrowserId);
                    WValue* uId = webview_value_new_string(const_cast<char*>(urlId.c_str()));
                    WValue* retMap = webview_value_new_map();
                    webview_value_set_string(retMap, "browserId", bId);
                    webview_value_set_string(retMap, "urlId", uId);
                    m_invokeFunc("onLoadStart", retMap);
                    webview_value_unref(bId);
                    webview_value_unref(uId);
                    webview_value_unref(retMap);
                }
            };

            m_handler->onLoadEnd = [=, this](int nBrowserId, std::string urlId)
            {
                if (m_invokeFunc)
                {
                    WValue* bId = webview_value_new_int(nBrowserId);
                    WValue* uId = webview_value_new_string(const_cast<char*>(urlId.c_str()));
                    WValue* retMap = webview_value_new_map();
                    webview_value_set_string(retMap, "browserId", bId);
                    webview_value_set_string(retMap, "urlId", uId);
                    m_invokeFunc("onLoadEnd", retMap);
                    webview_value_unref(bId);
                    webview_value_unref(uId);
                    webview_value_unref(retMap);
                }
            };

            m_handler->onContextMenuEvent = [=, this](int nBrowserId, const context_menu_info& info)
            {
                if (m_invokeFunc)
                {
                    WValue* retMap = webview_value_new_map();
                    std::vector<WValue*> owned;
                    auto put = [&](const char* key, WValue* v) {
                        webview_value_set_string(retMap, key, v);
                        owned.push_back(v);
                    };
                    put("browserId", webview_value_new_int(nBrowserId));
                    put("x", webview_value_new_int(info.x));
                    put("y", webview_value_new_int(info.y));
                    put("typeFlags", webview_value_new_int(info.typeFlags));
                    put("mediaType", webview_value_new_int(info.mediaType));
                    put("editFlags", webview_value_new_int(info.editFlags));
                    put("linkUrl", webview_value_new_string(const_cast<char*>(info.linkUrl.c_str())));
                    put("srcUrl", webview_value_new_string(const_cast<char*>(info.srcUrl.c_str())));
                    put("pageUrl", webview_value_new_string(const_cast<char*>(info.pageUrl.c_str())));
                    put("selectionText", webview_value_new_string(const_cast<char*>(info.selectionText.c_str())));
                    put("canGoBack", webview_value_new_bool(info.canGoBack));
                    put("canGoForward", webview_value_new_bool(info.canGoForward));
                    m_invokeFunc("onContextMenu", retMap);
                    for (auto* v : owned) webview_value_unref(v);
                    webview_value_unref(retMap);
                }
            };

            m_handler->onFindResultEvent = [=, this](int nBrowserId, int count, int activeMatch, bool finalUpdate)
            {
                if (m_invokeFunc)
                {
                    WValue* retMap = webview_value_new_map();
                    WValue* bId = webview_value_new_int(nBrowserId);
                    WValue* c = webview_value_new_int(count);
                    WValue* a = webview_value_new_int(activeMatch);
                    WValue* f = webview_value_new_bool(finalUpdate);
                    webview_value_set_string(retMap, "browserId", bId);
                    webview_value_set_string(retMap, "count", c);
                    webview_value_set_string(retMap, "activeMatch", a);
                    webview_value_set_string(retMap, "finalUpdate", f);
                    m_invokeFunc("onFindResult", retMap);
                    webview_value_unref(bId);
                    webview_value_unref(c);
                    webview_value_unref(a);
                    webview_value_unref(f);
                    webview_value_unref(retMap);
                }
            };

            m_handler->onZoomChangedEvent = [=, this](int nBrowserId, double level)
            {
                if (m_invokeFunc)
                {
                    WValue* retMap = webview_value_new_map();
                    WValue* bId = webview_value_new_int(nBrowserId);
                    WValue* l = webview_value_new_double(level);
                    webview_value_set_string(retMap, "browserId", bId);
                    webview_value_set_string(retMap, "level", l);
                    m_invokeFunc("onZoomChanged", retMap);
                    webview_value_unref(bId);
                    webview_value_unref(l);
                    webview_value_unref(retMap);
                }
            };

            m_handler->onUnhandledKeyEvent = [=, this](int nBrowserId, int keyCode, int modifiers)
            {
                if (m_invokeFunc)
                {
                    WValue* retMap = webview_value_new_map();
                    WValue* bId = webview_value_new_int(nBrowserId);
                    WValue* k = webview_value_new_int(keyCode);
                    WValue* m = webview_value_new_int(modifiers);
                    webview_value_set_string(retMap, "browserId", bId);
                    webview_value_set_string(retMap, "keyCode", k);
                    webview_value_set_string(retMap, "modifiers", m);
                    m_invokeFunc("onUnhandledKey", retMap);
                    webview_value_unref(bId);
                    webview_value_unref(k);
                    webview_value_unref(m);
                    webview_value_unref(retMap);
                }
            };

            m_handler->onNewWindowEvent = [=, this](int nBrowserId, std::string url, int disposition)
            {
                if (m_invokeFunc)
                {
                    WValue* retMap = webview_value_new_map();
                    WValue* bId = webview_value_new_int(nBrowserId);
                    WValue* u = webview_value_new_string(const_cast<char*>(url.c_str()));
                    WValue* d = webview_value_new_int(disposition);
                    webview_value_set_string(retMap, "browserId", bId);
                    webview_value_set_string(retMap, "url", u);
                    webview_value_set_string(retMap, "disposition", d);
                    m_invokeFunc("onNewWindow", retMap);
                    webview_value_unref(bId);
                    webview_value_unref(u);
                    webview_value_unref(d);
                    webview_value_unref(retMap);
                }
            };

            m_handler->onExternalLinkEvent = [=, this](int nBrowserId, std::string url, std::string source)
            {
                if (m_invokeFunc)
                {
                    WValue* retMap = webview_value_new_map();
                    WValue* bId = webview_value_new_int(nBrowserId);
                    WValue* u = webview_value_new_string(const_cast<char*>(url.c_str()));
                    WValue* s = webview_value_new_string(const_cast<char*>(source.c_str()));
                    webview_value_set_string(retMap, "browserId", bId);
                    webview_value_set_string(retMap, "url", u);
                    webview_value_set_string(retMap, "source", s);
                    m_invokeFunc("onExternalLink", retMap);
                    webview_value_unref(bId);
                    webview_value_unref(u);
                    webview_value_unref(s);
                    webview_value_unref(retMap);
                }
            };

            // 6browser patch: site permissions, screen sharing and page
            // dialogs are asked and answered by the host.
            m_handler->onPermissionRequestEvent = [=, this](int nBrowserId, int requestId, std::string origin, uint32_t permissions)
            {
                if (m_invokeFunc)
                {
                    WValue* retMap = webview_value_new_map();
                    WValue* bId = webview_value_new_int(nBrowserId);
                    WValue* rId = webview_value_new_int(requestId);
                    WValue* o = webview_value_new_string(const_cast<char*>(origin.c_str()));
                    WValue* p = webview_value_new_int(static_cast<int64_t>(permissions));
                    webview_value_set_string(retMap, "browserId", bId);
                    webview_value_set_string(retMap, "requestId", rId);
                    webview_value_set_string(retMap, "origin", o);
                    webview_value_set_string(retMap, "permissions", p);
                    m_invokeFunc("onPermissionRequest", retMap);
                    webview_value_unref(bId);
                    webview_value_unref(rId);
                    webview_value_unref(o);
                    webview_value_unref(p);
                    webview_value_unref(retMap);
                }
            };

            m_handler->onPermissionDismissedEvent = [=, this](int nBrowserId, int requestId)
            {
                if (m_invokeFunc)
                {
                    WValue* retMap = webview_value_new_map();
                    WValue* bId = webview_value_new_int(nBrowserId);
                    WValue* rId = webview_value_new_int(requestId);
                    webview_value_set_string(retMap, "browserId", bId);
                    webview_value_set_string(retMap, "requestId", rId);
                    m_invokeFunc("onPermissionDismissed", retMap);
                    webview_value_unref(bId);
                    webview_value_unref(rId);
                    webview_value_unref(retMap);
                }
            };

            m_handler->onScreenShareEvent = [=, this](int nBrowserId, std::string origin, bool audioOffered)
            {
                if (m_invokeFunc)
                {
                    WValue* retMap = webview_value_new_map();
                    WValue* bId = webview_value_new_int(nBrowserId);
                    WValue* o = webview_value_new_string(const_cast<char*>(origin.c_str()));
                    WValue* a = webview_value_new_bool(audioOffered);
                    webview_value_set_string(retMap, "browserId", bId);
                    webview_value_set_string(retMap, "origin", o);
                    webview_value_set_string(retMap, "audio", a);
                    m_invokeFunc("onScreenShareRequest", retMap);
                    webview_value_unref(bId);
                    webview_value_unref(o);
                    webview_value_unref(a);
                    webview_value_unref(retMap);
                }
            };

            m_handler->onScreenShareCancelledEvent = [=, this](int nBrowserId)
            {
                if (m_invokeFunc)
                {
                    WValue* retMap = webview_value_new_map();
                    WValue* bId = webview_value_new_int(nBrowserId);
                    webview_value_set_string(retMap, "browserId", bId);
                    m_invokeFunc("onScreenShareCancelled", retMap);
                    webview_value_unref(bId);
                    webview_value_unref(retMap);
                }
            };

            m_handler->onJsDialogEvent = [=, this](int nBrowserId, int requestId, int type, std::string origin, std::string message, std::string defaultText, bool isReload)
            {
                if (m_invokeFunc)
                {
                    WValue* retMap = webview_value_new_map();
                    WValue* bId = webview_value_new_int(nBrowserId);
                    WValue* rId = webview_value_new_int(requestId);
                    WValue* t = webview_value_new_int(type);
                    WValue* o = webview_value_new_string(const_cast<char*>(origin.c_str()));
                    WValue* m = webview_value_new_string_len(message.data(), message.size());
                    WValue* d = webview_value_new_string_len(defaultText.data(), defaultText.size());
                    WValue* r = webview_value_new_bool(isReload);
                    webview_value_set_string(retMap, "browserId", bId);
                    webview_value_set_string(retMap, "requestId", rId);
                    webview_value_set_string(retMap, "type", t);
                    webview_value_set_string(retMap, "origin", o);
                    webview_value_set_string(retMap, "message", m);
                    webview_value_set_string(retMap, "defaultText", d);
                    webview_value_set_string(retMap, "isReload", r);
                    m_invokeFunc("onJsDialog", retMap);
                    webview_value_unref(bId);
                    webview_value_unref(rId);
                    webview_value_unref(t);
                    webview_value_unref(o);
                    webview_value_unref(m);
                    webview_value_unref(d);
                    webview_value_unref(r);
                    webview_value_unref(retMap);
                }
            };

            m_handler->onJsDialogsClosedEvent = [=, this](int nBrowserId)
            {
                if (m_invokeFunc)
                {
                    WValue* retMap = webview_value_new_map();
                    WValue* bId = webview_value_new_int(nBrowserId);
                    webview_value_set_string(retMap, "browserId", bId);
                    m_invokeFunc("onJsDialogsClosed", retMap);
                    webview_value_unref(bId);
                    webview_value_unref(retMap);
                }
            };

			{
				std::lock_guard<std::mutex> lock(devToolsMutex);
				devToolsSink = [=, this](const std::string& message) {
					if (m_invokeFunc) {
						WValue* text = webview_value_new_string_len(message.data(), message.size());
						m_invokeFunc("devToolsMessage", text);
						webview_value_unref(text);
					}
				};
			}

			m_init = true;
		}
	}

	void WebviewPlugin::uninitCallback(){
		m_handler->onPaintCallback = nullptr;
		m_handler->onAcceleratedPaintCallback = nullptr;
		m_handler->onAcceleratedPopupCallback = nullptr;
		m_handler->onPopupHiddenCallback = nullptr;
		m_handler->onTooltipEvent = nullptr;
		m_handler->onCursorChangedEvent = nullptr;
		m_handler->onConsoleMessageEvent = nullptr;
		m_handler->onUrlChangedEvent = nullptr;
		m_handler->onTitleChangedEvent = nullptr;
		m_handler->onDownloadEvent = nullptr;
		m_handler->onJavaScriptChannelMessage = nullptr;
		m_handler->onFocusedNodeChangeMessage = nullptr;
		m_handler->onImeCompositionRangeChangedMessage = nullptr;
		m_handler->onContextMenuEvent = nullptr;
		m_handler->onFindResultEvent = nullptr;
		m_handler->onZoomChangedEvent = nullptr;
		m_handler->onNewWindowEvent = nullptr;
		m_handler->onExternalLinkEvent = nullptr;
		m_handler->onUnhandledKeyEvent = nullptr;
		m_handler->onPermissionRequestEvent = nullptr;
		m_handler->onPermissionDismissedEvent = nullptr;
		m_handler->onScreenShareEvent = nullptr;
		m_handler->onScreenShareCancelledEvent = nullptr;
		m_handler->onJsDialogEvent = nullptr;
		m_handler->onJsDialogsClosedEvent = nullptr;
		{
			std::lock_guard<std::mutex> lock(devToolsMutex);
			devToolsSink = nullptr;
		}
		m_init = false;
	}


    void WebviewPlugin::HandleMethodCall(std::string name, WValue* values, std::function<void(int ,WValue*)> result) {
		if (name.compare("init") == 0){
			if(!isCefInitialized){
				if(values != nullptr){
					userAgent = CefString(webview_value_get_string(values));
				}
				startCEF();
			}
			initCallback();
			result(1, nullptr);
		}
		else if (name.compare("setCancelAllEcho") == 0) {
			// 6browser patch: must come before "init", like setCachePath.
			if (values != nullptr && app) {
				app->SetCancelAllEcho(webview_value_get_bool(values));
			}
			result(1, nullptr);
		}
		else if (name.compare("setCachePath") == 0) {
			// 6browser patch: must come before "init"; CEF reads it once.
			if (values != nullptr) {
				cachePath = webview_value_get_string(values);
			}
			result(1, nullptr);
		}
		else if (name.compare("devToolsSend") == 0) {
			// 6browser patch: one DevTools protocol message (JSON) for the
			// browser target. The reply arrives as "devToolsMessage".
#ifdef _WIN32
			const char* message = values != nullptr ? webview_value_get_string(values) : nullptr;
			if (devToolsWrite == nullptr || message == nullptr) {
				result(-1, nullptr);
				return;
			}
			std::string data(message);
			data.push_back('\0');
			DWORD written = 0;
			const bool ok = WriteFile(devToolsWrite, data.data(), DWORD(data.size()), &written, nullptr) &&
				written == data.size();
			result(ok ? 1 : -1, nullptr);
#else
			result(0, nullptr);
#endif
		}
		else if (name.compare("quit") == 0) {
			//only call this method when you want to quit the app
			stopCEF();
			result(1, nullptr);
		}
		else if (name.compare("create") == 0 || name.compare("createIncognito") == 0) {
			std::string url = webview_value_get_string(values);
			const bool incognito = name.compare("createIncognito") == 0;
			m_handler->createBrowser(url, [=, this](int browserId) {
				std::shared_ptr<WebviewTexture> renderer = m_createTextureFunc();
				{
					std::lock_guard<std::mutex> lock(m_renderersMutex);
					m_renderers[browserId] = renderer;
				}
				WValue	*response = webview_value_new_list();
				webview_value_append(response, webview_value_new_int(browserId));
				webview_value_append(response, webview_value_new_int(renderer->textureId));
				result(1, response);
				webview_value_unref(response);
			}, incognito);
		}
		else if (name.compare("close") == 0) {
			int browserId = int(webview_value_get_int(values));
			m_handler->closeBrowser(browserId);
			{
				std::lock_guard<std::mutex> lock(m_renderersMutex);
				m_renderers.erase(browserId);
			}
			result(1, nullptr);
		}
		else if (name.compare("loadUrl") == 0) {
			int browserId = int(webview_value_get_int(webview_value_get_list_value(values, 0)));
			const auto url = webview_value_get_string(webview_value_get_list_value(values, 1));
			if(url != nullptr){
				m_handler->loadUrl(browserId, url);
				result(1, nullptr);
			}
		}
		else if (name.compare("setSize") == 0) {
			int browserId = int(webview_value_get_int(webview_value_get_list_value(values, 0)));
			const auto dpi = webview_value_get_double(webview_value_get_list_value(values, 1));
			const auto width = webview_value_get_double(webview_value_get_list_value(values, 2));
			const auto height = webview_value_get_double(webview_value_get_list_value(values, 3));
			m_handler->changeSize(browserId, (float)dpi, (int)std::round(width), (int)std::round(height));
			result(1, nullptr);
		}
		else if (name.compare("cursorClickDown") == 0 
			|| name.compare("cursorClickUp") == 0 
			|| name.compare("cursorMove") == 0 
			|| name.compare("cursorDragging") == 0
			|| name.compare("cursorLeave") == 0
			|| name.compare("cursorCancel") == 0) {
			result(cursorAction(values, name), nullptr);
		}
		else if (name.compare("setVisible") == 0) {
			int browserId = int(webview_value_get_int(webview_value_get_list_value(values, 0)));
			bool visible = webview_value_get_bool(webview_value_get_list_value(values, 1));
			m_handler->setVisible(browserId, visible);
			result(1, nullptr);
		}
		else if (name.compare("setScrollDelta") == 0) {
			int browserId = int(webview_value_get_int(webview_value_get_list_value(values, 0)));
			auto x = webview_value_get_int(webview_value_get_list_value(values, 1));
			auto y = webview_value_get_int(webview_value_get_list_value(values, 2));
			// 6browser patch: fractional DIP deltas and the modifier keys.
			auto number = [](WValue* v) {
				return webview_value_get_type(v) == Webview_Value_Type_Double
					? webview_value_get_double(v)
					: static_cast<double>(webview_value_get_int(v));
			};
			const double deltaX = number(webview_value_get_list_value(values, 3));
			const double deltaY = number(webview_value_get_list_value(values, 4));
			const int modifiers = webview_value_get_len(values) > 5
				? int(webview_value_get_int(webview_value_get_list_value(values, 5)))
				: 0;
			m_handler->sendScrollEvent(browserId, (int)x, (int)y, deltaX, deltaY, modifiers);
			result(1, nullptr);
		}
		else if (name.compare("goForward") == 0) {
			int browserId = int(webview_value_get_int(values));
			m_handler->goForward(browserId);
			result(1, nullptr);
		}
		else if (name.compare("goBack") == 0) {
			int browserId = int(webview_value_get_int(values));
			m_handler->goBack(browserId);
			result(1, nullptr);
		}
		else if (name.compare("reload") == 0) {
			int browserId = int(webview_value_get_int(values));
			m_handler->reload(browserId);
			result(1, nullptr);
		}
		else if (name.compare("inspectElementAt") == 0) {
			int browserId = int(webview_value_get_int(webview_value_get_list_value(values, 0)));
			int x = int(webview_value_get_int(webview_value_get_list_value(values, 1)));
			int y = int(webview_value_get_int(webview_value_get_list_value(values, 2)));
			m_handler->inspectElementAt(browserId, x, y);
			result(1, nullptr);
		}
		else if (name.compare("editCommand") == 0) {
			int browserId = int(webview_value_get_int(webview_value_get_list_value(values, 0)));
			const auto command = webview_value_get_string(webview_value_get_list_value(values, 1));
			if (command != nullptr) m_handler->editCommand(browserId, command);
			result(1, nullptr);
		}
		else if (name.compare("startDownload") == 0) {
			int browserId = int(webview_value_get_int(webview_value_get_list_value(values, 0)));
			const auto url = webview_value_get_string(webview_value_get_list_value(values, 1));
			if (url != nullptr) m_handler->startDownload(browserId, url);
			result(1, nullptr);
		}
		else if (name.compare("respondPermission") == 0) {
			// 6browser patch: [requestId, result: 0 dismissed, 1 allowed, 2 blocked].
			int requestId = int(webview_value_get_int(webview_value_get_list_value(values, 0)));
			int answer = int(webview_value_get_int(webview_value_get_list_value(values, 1)));
			m_handler->respondPermission(requestId, answer);
			result(1, nullptr);
		}
		else if (name.compare("respondScreenShare") == 0) {
			// [browserId, source id (empty cancels), share system audio].
			int browserId = int(webview_value_get_int(webview_value_get_list_value(values, 0)));
			const auto source = webview_value_get_string(webview_value_get_list_value(values, 1));
			bool audio = webview_value_get_bool(webview_value_get_list_value(values, 2));
			m_handler->respondScreenShare(browserId, source != nullptr ? source : "", audio);
			result(1, nullptr);
		}
		else if (name.compare("respondJsDialog") == 0) {
			// [requestId, ok, text].
			int requestId = int(webview_value_get_int(webview_value_get_list_value(values, 0)));
			bool ok = webview_value_get_bool(webview_value_get_list_value(values, 1));
			const auto text = webview_value_get_string(webview_value_get_list_value(values, 2));
			m_handler->respondJsDialog(requestId, ok, text != nullptr ? text : "");
			result(1, nullptr);
		}
		else if (name.compare("setSitePermission") == 0) {
			// [origin, permission kinds, cef_content_setting_values_t].
			const auto origin = webview_value_get_string(webview_value_get_list_value(values, 0));
			int64_t kinds = webview_value_get_int(webview_value_get_list_value(values, 1));
			int value = int(webview_value_get_int(webview_value_get_list_value(values, 2)));
			if (origin != nullptr) m_handler->setSitePermission(origin, static_cast<uint32_t>(kinds), value);
			result(1, nullptr);
		}
		else if (name.compare("systemAudioSupported") == 0) {
			WValue* supported = webview_value_new_bool(WebviewHandler::systemAudioSupported());
			result(1, supported);
			webview_value_unref(supported);
		}
		else if (name.compare("stopLoad") == 0) {
			m_handler->stopLoad(int(webview_value_get_int(values)));
			result(1, nullptr);
		}
		else if (name.compare("reloadIgnoreCache") == 0) {
			m_handler->reloadIgnoreCache(int(webview_value_get_int(values)));
			result(1, nullptr);
		}
		else if (name.compare("print") == 0) {
			m_handler->print(int(webview_value_get_int(values)));
			result(1, nullptr);
		}
		else if (name.compare("zoom") == 0) {
			int browserId = int(webview_value_get_int(webview_value_get_list_value(values, 0)));
			int command = int(webview_value_get_int(webview_value_get_list_value(values, 1)));
			m_handler->zoom(browserId, command);
			result(1, nullptr);
		}
		else if (name.compare("find") == 0) {
			int browserId = int(webview_value_get_int(webview_value_get_list_value(values, 0)));
			const auto text = webview_value_get_string(webview_value_get_list_value(values, 1));
			bool forward = webview_value_get_bool(webview_value_get_list_value(values, 2));
			bool matchCase = webview_value_get_bool(webview_value_get_list_value(values, 3));
			bool findNext = webview_value_get_bool(webview_value_get_list_value(values, 4));
			if (text != nullptr) m_handler->find(browserId, text, forward, matchCase, findNext);
			result(1, nullptr);
		}
		else if (name.compare("stopFinding") == 0) {
			int browserId = int(webview_value_get_int(webview_value_get_list_value(values, 0)));
			bool clearSelection = webview_value_get_bool(webview_value_get_list_value(values, 1));
			m_handler->stopFinding(browserId, clearSelection);
			result(1, nullptr);
		}
		else if (name.compare("openDevTools") == 0) {			
			int browserId = int(webview_value_get_int(values));
			m_handler->openDevTools(browserId);
			result(1, nullptr);
		}
		else if (name.compare("imeSetComposition") == 0) {
			int browserId = int(webview_value_get_int(webview_value_get_list_value(values, 0)));
			const auto text = webview_value_get_string(webview_value_get_list_value(values, 1));
			// Non-empty preedit → composition active; empty preedit means the IME
			// cleared it (e.g. the user deleted the last composing letter).
			setComposingForBrowser(browserId, text != nullptr && text[0] != '\0');
			m_handler->imeSetComposition(browserId, text);
			result(1, nullptr);
		} 
		else if (name.compare("imeCommitText") == 0) {
			int browserId = int(webview_value_get_int(webview_value_get_list_value(values, 0)));
			const auto text = webview_value_get_string(webview_value_get_list_value(values, 1));
			// Commit ends the active composition.
			setComposingForBrowser(browserId, false);
			m_handler->imeCommitText(browserId, text);
			result(1, nullptr);
		} 
		else if (name.compare("setClientFocus") == 0) {
			int browserId = int(webview_value_get_int(webview_value_get_list_value(values, 0)));
			if (auto renderer = rendererFor(browserId)) {
				bool focused = webview_value_get_bool(webview_value_get_list_value(values, 1));
				renderer->isFocused = focused;
				// Losing focus ends any composition: the OS IME drops marked text,
				// but CEF's SetFocus(false) does not blur the DOM node, so no
				// FocusedNodeChanged fires to clear it — a stale flag would then
				// mis-route the first keys after the webview is refocused.
				if (!focused) {
					renderer->composing = false;
				}
				m_handler->setClientFocus(browserId, focused);
			}
			result(1, nullptr);
		}
		else if(name.compare("setCookie") == 0){
			const auto domain = webview_value_get_string(webview_value_get_list_value(values, 0));
			const auto key = webview_value_get_string(webview_value_get_list_value(values, 1));
			const auto value = webview_value_get_string(webview_value_get_list_value(values, 2));
			m_handler->setCookie(domain, key, value);
			result(1, nullptr);
		}
		else if (name.compare("deleteCookie") == 0) {
			const auto domain = webview_value_get_string(webview_value_get_list_value(values, 0));
			const auto key = webview_value_get_string(webview_value_get_list_value(values, 1));
			m_handler->deleteCookie(domain, key);
			result(1, nullptr);
		}
		else if (name.compare("visitAllCookies") == 0) {
			m_handler->visitAllCookies([=](std::map<std::string, std::map<std::string, std::string>> cookies){
				WValue* retMap = webview_value_new_map();
				for (auto &cookie : cookies)
				{
					WValue* tempMap = webview_value_new_map();
					for (auto &c : cookie.second)
					{
						WValue * val = webview_value_new_string(const_cast<char *>(c.second.c_str()));
						webview_value_set_string(tempMap, c.first.c_str(), val);
						webview_value_unref(val);
					}
					webview_value_set_string(retMap, cookie.first.c_str(), tempMap);
					webview_value_unref(tempMap);
				}
				result(1, retMap);	
				webview_value_unref(retMap);
			});
		}
		else if (name.compare("visitUrlCookies") == 0) {
			const auto domain = webview_value_get_string(webview_value_get_list_value(values, 0));
			const auto isHttpOnly = webview_value_get_bool(webview_value_get_list_value(values, 1));
			m_handler->visitUrlCookies(domain, isHttpOnly,[=](std::map<std::string, std::map<std::string, std::string>> cookies){
				WValue* retMap = webview_value_new_map();
				for (auto &cookie : cookies)
				{
					WValue* tempMap = webview_value_new_map();
					for (auto &c : cookie.second)
					{
						WValue * val = webview_value_new_string(const_cast<char *>(c.second.c_str()));
						webview_value_set_string(tempMap, c.first.c_str(), val);
						webview_value_unref(val);
					}
					webview_value_set_string(retMap, cookie.first.c_str(), tempMap);
					webview_value_unref(tempMap);
				}
				result(1, retMap);	
				webview_value_unref(retMap);
			});
		}
		else if(name.compare("setJavaScriptChannels") == 0){
			int browserId = int(webview_value_get_int(webview_value_get_list_value(values, 0)));
			WValue *list = webview_value_get_list_value(values, 1);
			auto len = webview_value_get_len(list);
			std::vector<std::string> channels;
			for(size_t i = 0; i < len; i++){
				auto channel = webview_value_get_string(webview_value_get_list_value(list, i));
				channels.push_back(channel);
			}
			m_handler->setJavaScriptChannels(browserId, channels);
			result(1, nullptr);
		}
		else if (name.compare("sendJavaScriptChannelCallBack") == 0) {
			const auto error = webview_value_get_bool(webview_value_get_list_value(values, 0));
			const auto ret = webview_value_get_string(webview_value_get_list_value(values, 1));
			const auto callbackId = webview_value_get_string(webview_value_get_list_value(values, 2));
			const auto browserId = int(webview_value_get_int(webview_value_get_list_value(values, 3)));
			const auto frameId = webview_value_get_string(webview_value_get_list_value(values, 4));
			m_handler->sendJavaScriptChannelCallBack(error, ret, callbackId, browserId, frameId);
			result(1, nullptr);
		}
		else if (name.compare("sendKeyEvent") == 0) {
			int type = int(webview_value_get_int(webview_value_get_list_value(values, 1)));
			int keyCode = int(webview_value_get_int(webview_value_get_list_value(values, 2)));
			int modifiers = int(webview_value_get_int(webview_value_get_list_value(values, 3)));
			int character = int(webview_value_get_int(webview_value_get_list_value(values, 4)));
			int unmodifiedCharacter = int(webview_value_get_int(webview_value_get_list_value(values, 5)));
			
			CefKeyEvent keyEvent;
			keyEvent.type = static_cast<cef_key_event_type_t>(type);
			keyEvent.windows_key_code = keyCode;
			keyEvent.modifiers = modifiers;
			keyEvent.character = static_cast<char16_t>(character);
			keyEvent.unmodified_character = static_cast<char16_t>(unmodifiedCharacter);
			
			sendKeyEvent(keyEvent);
			result(1, nullptr);
		}
		else if(name.compare("hasNativeKeySupport") == 0) {
#if defined(HAS_GTK) || defined(OS_WIN) || defined(OS_MAC)
			// Desktop Linux (GTK via processKeyEventForCEF), Windows (WM_KEYDOWN)
			// and macOS (NSEventMaskKeyDown) all deliver keys to CEF natively.
			bool hasNativeKeySupport = true;
#else
			// eLinux (no GTK): use Dart-side handling.
			bool hasNativeKeySupport = false;
#endif
			WValue* ret = webview_value_new_bool(hasNativeKeySupport);
			result(1, ret);
			webview_value_unref(ret);
		}
		else if(name.compare("executeJavaScript") == 0){
			int browserId = int(webview_value_get_int(webview_value_get_list_value(values, 0)));
			const auto code = webview_value_get_string(webview_value_get_list_value(values, 1));
			m_handler->executeJavaScript(browserId, code);
			result(1, nullptr);
		}
		else if(name.compare("evaluateJavascript") == 0){
			int browserId = int(webview_value_get_int(webview_value_get_list_value(values, 0)));
			const auto code = webview_value_get_string(webview_value_get_list_value(values, 1));
			m_handler->executeJavaScript(browserId, code, [=](CefRefPtr<CefValue> values){
                WValue* retValue;

                if (values == nullptr) {
                    result(1, nullptr);
                    return;
                }

                switch(values->GetType()) {
                    case VTYPE_BOOL:
                        retValue = webview_value_new_bool(values->GetBool());
                        break;
                    case VTYPE_DOUBLE:
                        retValue = webview_value_new_double(values->GetDouble());
                        break;
                    case VTYPE_INT:
                        retValue = webview_value_new_int(values->GetInt());
                        break;
                    case VTYPE_STRING:
                        retValue = webview_value_new_string(values->GetString().ToString().c_str());
                        break;
                    case VTYPE_LIST: {
                        retValue = webview_value_new_list();
                        CefRefPtr<CefListValue> list = values->GetList();
                        
                        if (list) {
                            for (size_t i = 0; i < list->GetSize(); ++i) {
                                CefValueType type = list->GetType(i);
                                CefRefPtr<CefValue> listItem = list->GetValue(i);

                                if (type == VTYPE_INT) {
                                    webview_value_append(retValue, webview_value_new_int(listItem->GetInt()));
                                } else if (type == VTYPE_BOOL) {
                                    webview_value_append(retValue, webview_value_new_bool(listItem->GetBool()));
                                } else if (type == VTYPE_STRING) {
                                    webview_value_append(retValue, webview_value_new_string(listItem->GetString().ToString().c_str()));
                                } else if (type == VTYPE_DOUBLE) {
                                    webview_value_append(retValue, webview_value_new_double(listItem->GetDouble()));
                                } else {
                                    continue;
                                }
                            }
                        }
                        break;
                    }
                    default:
                        // Return null as fallback
                        result(1, nullptr);
                        return;
                }

				result(1, retValue);
				webview_value_unref(retValue);
			});
		}
		else {
			result = 0;
		}
	}

	void WebviewPlugin::imeSetCompositionNative(const std::wstring& text, int cursor)
	{
		m_handler->imeSetCompositionNative(text, cursor);
	}

	void WebviewPlugin::imeCommitTextNative(const std::wstring& text)
	{
		m_handler->imeCommitTextNative(text);
	}

	void WebviewPlugin::imeFinishCompositionNative()
	{
		m_handler->imeFinishComposition();
	}

	void WebviewPlugin::imeCancelCompositionNative()
	{
		m_handler->imeCancelComposition();
	}

	void WebviewPlugin::sendKeyEvent(CefKeyEvent& ev)
	{
		m_handler->sendKeyEvent(ev);
		if(ev.type == KEYEVENT_RAWKEYDOWN && ev.windows_key_code == 0x7B && (ev.modifiers & EVENTFLAG_CONTROL_DOWN) != 0){
			for(auto& render : renderersSnapshot()){
				if(render.second->isFocused){
					m_handler->openDevTools(render.first);
				}
			}
		}
	}

	void WebviewPlugin::setInvokeMethodFunc(std::function<void(std::string, WValue*)> func){
		m_invokeFunc = func;
	}

	void WebviewPlugin::setCreateTextureFunc(std::function<std::shared_ptr<WebviewTexture>()> func)
	{
		m_createTextureFunc = func;
	}
	
	bool WebviewPlugin::getAnyBrowserFocused(){
		return focusedBrowserId() >= 0;
	}

	int WebviewPlugin::focusedBrowserId(){
		for(auto& render : renderersSnapshot()){
			if(render.second->isFocused){
				return render.first;
			}
		}
		return -1;
	}

	bool WebviewPlugin::isEditableFocused(){
		int id = focusedBrowserId();
		if(id < 0){
			return false;
		}
		auto renderer = rendererFor(id);
		return renderer && renderer->editableFocused;
	}

	bool WebviewPlugin::isComposing(){
		int id = focusedBrowserId();
		if(id < 0){
			return false;
		}
		auto renderer = rendererFor(id);
		return renderer && renderer->composing;
	}

	void WebviewPlugin::setComposingForBrowser(int browserId, bool composing){
		if (auto renderer = rendererFor(browserId)) {
			renderer->composing = composing;
		}
	}

	void WebviewPlugin::tickBeginFrame(){
		if (m_handler) {
			m_handler->sendExternalBeginFrame();
		}
	}
	
	int WebviewPlugin::cursorAction(WValue *args, std::string name) {
		if (!args || webview_value_get_len(args) < 3) {
			return 0;
		}
		auto arg = [args](size_t i, int fallback) {
			return webview_value_get_len(args) > i
				? int(webview_value_get_int(webview_value_get_list_value(args, i))) : fallback;
		};
		int browserId = arg(0, 0);
		int x = arg(1, 0);
		int y = arg(2, 0);
		// 6browser patch: optional mouse button (0 left, 1 middle, 2 right),
		// click count and CEF modifier flags.
		int button = arg(3, 0);
		int clickCount = arg(4, 1);
		int modifiers = arg(5, 0);
		if (name.compare("cursorClickDown") == 0) {
			m_handler->cursorClick(browserId, x, y, false, button, clickCount, modifiers);
		}
		else if (name.compare("cursorClickUp") == 0) {
			m_handler->cursorClick(browserId, x, y, true, button, clickCount, modifiers);
		}
		else if (name.compare("cursorMove") == 0) {
			m_handler->cursorMove(browserId, x, y, false, modifiers);
		}
		else if (name.compare("cursorDragging") == 0) {
			m_handler->cursorMove(browserId, x, y, true, modifiers);
		}
		else if (name.compare("cursorLeave") == 0) {
			m_handler->cursorLeave(browserId, x, y);
		}
		else if (name.compare("cursorCancel") == 0) {
			m_handler->cursorCancel(browserId, x, y, button);
		}
		return 1;
	}

	int initCEFProcesses(CefMainArgs args)
	{
		mainArgs = args;
		return initCEFProcesses();
	}

	int initCEFProcesses()
	{
#ifdef OS_MAC
		CefScopedLibraryLoader loader;
		if(!loader.LoadInMain()) {
			printf("load cef err");
		}
#endif
		// handler = new WebviewHandler();
		app = new WebviewApp();
#ifdef OS_MAC
		// No bundled helper resolved → fall back to single-process so consumers
		// that haven't added the CEF helper apps keep working (mode 3 appends
		// the "single-process" switch in OnBeforeCommandLineProcessing).
		if (g_macSubprocessPath.empty()) {
			app->SetProcessMode(3);
		}
#endif
		return CefExecuteProcess(mainArgs, app, nullptr);
	}

	void startCEF()
	{
		CefSettings cefs;
		cefs.windowless_rendering_enabled = true;
		cefs.no_sandbox = true;
		if (!cachePath.empty()) {
			// 6browser patch: each browser profile keeps its cookies, storage
			// and cache in its own folder. CEF also allows only one process per
			// root_cache_path, so every profile window needs its own.
			CefString(&cefs.root_cache_path) = cachePath;
			CefString(&cefs.cache_path) = cachePath;
		}
#ifdef _WIN32
		// 6browser patch: persistent profile (cookies, localStorage, cache) in
		// %APPDATA%/6arshid/6browser/cef_profile. Without cache_path CEF
		// keeps everything in memory and the user is logged out on every start.
		else {
			PWSTR roaming = nullptr;
			if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &roaming)) && roaming) {
				std::filesystem::path profile = std::filesystem::path(roaming) / L"6arshid" / L"6browser" / L"cef_profile";
				CoTaskMemFree(roaming);
				std::error_code ec;
				std::filesystem::create_directories(profile, ec);
				if (!ec) {
					CefString(&cefs.root_cache_path) = profile.wstring();
					CefString(&cefs.cache_path) = profile.wstring();
				}
			}
		}
#endif
		if(!userAgent.empty()){
			CefString(&cefs.user_agent_product) = userAgent;
		}
		//locale language setting
		//CefString(&cefs.locale) = "zh-CN";
#ifdef OS_MAC
		//cef message loop handle by MainApplication on mac
		cefs.external_message_pump = true;
		// Multi-process: point CEF at the bundled helper executable and the
		// framework. The platform layer fills these from the app bundle.
		if (!g_macSubprocessPath.empty()) {
			CefString(&cefs.browser_subprocess_path) = g_macSubprocessPath;
		}
		if (!g_macFrameworkDirPath.empty()) {
			CefString(&cefs.framework_dir_path) = g_macFrameworkDirPath;
		}
		if (!g_macMainBundlePath.empty()) {
			CefString(&cefs.main_bundle_path) = g_macMainBundlePath;
		}
#else
		//cef message run in another thread on windows/linux
		cefs.multi_threaded_message_loop = true;
#endif
#ifdef _WIN32
		// 6browser patch: private DevTools pipe to the browser target (loading
		// and removing extensions). Chromium adopts its two ends through
		// --remote-debugging-io-pipes (WebviewApp); the handles are not
		// inheritable, so only this process can use the pipe.
		HANDLE chromeRead = nullptr, ourWrite = nullptr, ourRead = nullptr, chromeWrite = nullptr;
		if (CreatePipe(&chromeRead, &ourWrite, nullptr, 1 << 16)) {
			if (CreatePipe(&ourRead, &chromeWrite, nullptr, 1 << 16)) {
				devToolsWrite = ourWrite;
				app->SetDevToolsPipes(
					std::to_string(reinterpret_cast<uintptr_t>(chromeRead)) + "," +
					std::to_string(reinterpret_cast<uintptr_t>(chromeWrite)));
				std::thread(readDevToolsReplies, ourRead).detach();
			} else {
				CloseHandle(chromeRead);
				CloseHandle(ourWrite);
			}
		}
#endif
		CefInitialize(mainArgs, cefs, app.get(), nullptr);
	}

	void doMessageLoopWork(){
		CefDoMessageLoopWork();
	}

	void SwapBufferFromBgraToRgba(void* _dest, const void* _src, int width, int height) {
		int32_t* dest = (int32_t*)_dest;
		int32_t* src = (int32_t*)_src;
		int32_t rgba;
		int32_t bgra;
		int length = width * height;
		for (int i = 0; i < length; i++) {
			bgra = src[i];
			// BGRA in hex = 0xAARRGGBB.
			rgba = (bgra & 0x00ff0000) >> 16 // Red >> Blue.
				| (bgra & 0xff00ff00) // Green Alpha.
				| (bgra & 0x000000ff) << 16; // Blue >> Red.
			dest[i] = rgba;
		}
	}

    void stopCEF()
    {
		CefShutdown();
    }
}
