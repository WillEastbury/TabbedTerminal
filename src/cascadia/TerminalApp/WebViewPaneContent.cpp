// Copyright (c) Microsoft Corporation.
// Licensed under the MIT license.

#include "pch.h"
#include "WebViewPaneContent.h"
#include "Utils.h"
#include <wrl.h>
#include <wil/resource.h>
#include <commctrl.h>
#pragma comment(lib, "comctl32.lib")
#include <algorithm>

using namespace winrt::Windows::Foundation;
using namespace winrt::Windows::UI::Xaml;
using namespace winrt::Microsoft::Terminal::Settings::Model;
using namespace Microsoft::WRL;

namespace winrt::TerminalApp::implementation
{
    namespace
    {
        constexpr wchar_t kWebViewHostClassName[] = L"TabbedTerminalWebViewHost";

        LRESULT CALLBACK WebViewHostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
        {
            switch (msg)
            {
            case WM_ERASEBKGND:
                return 1;
            case WM_MOUSEACTIVATE:
                return MA_ACTIVATE;
            case WM_SETFOCUS:
                if (auto* self = reinterpret_cast<WebViewPaneContent*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA)))
                {
                    self->Focus(FocusState::Pointer);
                }
                return 0;
            case WM_ACTIVATE:
                if (LOWORD(wParam) != WA_INACTIVE)
                {
                    if (auto* self = reinterpret_cast<WebViewPaneContent*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA)))
                    {
                        self->Focus(FocusState::Pointer);
                    }
                }
                break;
            default:
                break;
            }
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }

        void EnsureWebViewHostClassRegistered()
        {
            static bool s_registered = false;
            if (s_registered)
            {
                return;
            }
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = WebViewHostWndProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.lpszClassName = kWebViewHostClassName;
            if (RegisterClassExW(&wc) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS)
            {
                s_registered = true;
            }
        }

        LRESULT CALLBACK HostSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR /*dwRefData*/)
        {
            if (msg == WM_NCDESTROY)
            {
                RemoveWindowSubclass(hwnd, HostSubclassProc, uIdSubclass);
            }
            else if (msg == WM_MOVE || msg == WM_SIZE || msg == WM_WINDOWPOSCHANGED || msg == WM_SHOWWINDOW)
            {
                WebViewPaneContent::NotifyHostChanged(hwnd);
            }
            return DefSubclassProc(hwnd, msg, wParam, lParam);
        }
    }

    std::vector<WebViewPaneContent*> WebViewPaneContent::s_instances;
    bool WebViewPaneContent::s_overlaySuppressed{ false };

    WebViewPaneContent::WebViewPaneContent(const winrt::hstring& url, const winrt::hstring& title) :
        _url(url),
        _homeUrl(url),
        _title(title)
    {
        s_instances.push_back(this);
        _BuildUI();
    }

    WebViewPaneContent::~WebViewPaneContent()
    {
        s_instances.erase(std::remove(s_instances.begin(), s_instances.end(), this), s_instances.end());
        if (_hostHwnd && IsWindow(_hostHwnd))
        {
            RemoveWindowSubclass(_hostHwnd, HostSubclassProc, reinterpret_cast<UINT_PTR>(this));
        }
        if (_containerHwnd)
        {
            SetWindowLongPtrW(_containerHwnd, GWLP_USERDATA, 0);
            DestroyWindow(_containerHwnd);
            _containerHwnd = nullptr;
        }
    }

    void WebViewPaneContent::NotifyHostChanged(HWND hostHwnd)
    {
        const auto snapshot = s_instances;
        for (auto* inst : snapshot)
        {
            if (inst && !inst->_closed && inst->_hostHwnd == hostHwnd)
            {
                inst->_lastBounds = RECT{ 0, 0, 0, 0 };
                inst->_SyncVisibility();
            }
        }
    }

    void WebViewPaneContent::SetOverlaySuppressed(bool suppressed)
    {
        if (s_overlaySuppressed == suppressed)
        {
            return;
        }
        s_overlaySuppressed = suppressed;
        const auto snapshot = s_instances;
        for (auto* inst : snapshot)
        {
            if (inst && !inst->_closed)
            {
                inst->_SyncVisibility();
            }
        }
    }

    void WebViewPaneContent::_SyncVisibility()
    {
        if (_containerHwnd && !IsWindow(_containerHwnd))
        {
            _containerHwnd = nullptr;
        }
        const bool hostVisible = (_hostHwnd && IsWindow(_hostHwnd) && IsWindowVisible(_hostHwnd) && !IsIconic(_hostHwnd));
        const bool visible = (!_closed && _isLoaded && !s_overlaySuppressed && hostVisible);
        if (_containerHwnd)
        {
            if (visible)
            {
                _lastBounds = RECT{ 0, 0, 0, 0 };
                _UpdateBounds();
                ShowWindow(_containerHwnd, SW_SHOWNOACTIVATE);
                SetWindowPos(_containerHwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
            else
            {
                ShowWindow(_containerHwnd, SW_HIDE);
            }
        }
        if (_controller)
        {
            _controller->put_IsVisible(visible ? TRUE : FALSE);
        }
    }

    void WebViewPaneContent::_BuildUI()
    {
        namespace WUX = winrt::Windows::UI::Xaml;

        _grid = WUX::Controls::Grid();
        _grid.Background(WUX::Media::SolidColorBrush{ winrt::Windows::UI::ColorHelper::FromArgb(255, 24, 24, 24) });

        WUX::Controls::RowDefinition urlRow;
        urlRow.Height(WUX::GridLengthHelper::Auto());
        WUX::Controls::RowDefinition contentRow;
        contentRow.Height(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
        _grid.RowDefinitions().Append(urlRow);
        _grid.RowDefinitions().Append(contentRow);

        // URL bar: [Back] [Forward] [Refresh] [Home] [URL TextBox (*)] [Go]
        auto urlBar = WUX::Controls::Grid();
        urlBar.Padding(WUX::ThicknessHelper::FromLengths(4, 3, 4, 3));
        urlBar.ColumnSpacing(4);
        urlBar.Background(WUX::Media::SolidColorBrush{ winrt::Windows::UI::ColorHelper::FromArgb(255, 30, 30, 30) });

        for (int i = 0; i < 6; ++i)
        {
            WUX::Controls::ColumnDefinition col;
            col.Width(i == 4
                          ? WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star)
                          : WUX::GridLengthHelper::Auto());
            urlBar.ColumnDefinitions().Append(col);
        }

        auto makeNavButton = [](const wchar_t* glyph) {
            auto btn = WUX::Controls::Button();
            WUX::Controls::FontIcon icon;
            icon.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
            icon.Glyph(glyph);
            icon.FontSize(12);
            btn.Content(icon);
            btn.Padding(WUX::ThicknessHelper::FromLengths(6, 4, 6, 4));
            btn.MinWidth(28);
            btn.MinHeight(28);
            return btn;
        };

        auto backBtn = makeNavButton(L"\xE72B");
        auto fwdBtn = makeNavButton(L"\xE72A");
        auto refreshBtn = makeNavButton(L"\xE72C");
        auto homeBtn = makeNavButton(L"\xE80F");

        _urlBox = WUX::Controls::TextBox();
        _urlBox.Text(_url);
        _urlBox.MinWidth(120);
        _urlBox.HorizontalAlignment(WUX::HorizontalAlignment::Stretch);
        _urlBox.VerticalAlignment(WUX::VerticalAlignment::Center);

        auto goBtn = WUX::Controls::Button();
        goBtn.Content(winrt::box_value(L"Go"));
        goBtn.Padding(WUX::ThicknessHelper::FromLengths(10, 4, 10, 4));
        goBtn.MinHeight(28);

        WUX::Controls::Grid::SetColumn(backBtn, 0);
        WUX::Controls::Grid::SetColumn(fwdBtn, 1);
        WUX::Controls::Grid::SetColumn(refreshBtn, 2);
        WUX::Controls::Grid::SetColumn(homeBtn, 3);
        WUX::Controls::Grid::SetColumn(_urlBox, 4);
        WUX::Controls::Grid::SetColumn(goBtn, 5);
        urlBar.Children().Append(backBtn);
        urlBar.Children().Append(fwdBtn);
        urlBar.Children().Append(refreshBtn);
        urlBar.Children().Append(homeBtn);
        urlBar.Children().Append(_urlBox);
        urlBar.Children().Append(goBtn);
        WUX::Controls::Grid::SetRow(urlBar, 0);
        _grid.Children().Append(urlBar);

        // Status text in the content area (shown while initializing)
        _statusText = WUX::Controls::TextBlock();
        _statusText.Text(L"Loading " + _url + L"...");
        _statusText.HorizontalAlignment(WUX::HorizontalAlignment::Center);
        _statusText.VerticalAlignment(WUX::VerticalAlignment::Center);
        _statusText.Foreground(WUX::Media::SolidColorBrush{ winrt::Windows::UI::ColorHelper::FromArgb(255, 160, 160, 160) });
        WUX::Controls::Grid::SetRow(_statusText, 1);
        _grid.Children().Append(_statusText);

        // Capture weak_ref so delayed XAML Unloaded/LayoutUpdated ticks never dereference a destroyed object.
        auto weakThis = get_weak();
        auto navigateFromBox = [weakThis]() {
            auto self = weakThis.get();
            if (!self || self->_closed || !self->_urlBox)
                return;
            self->Navigate(self->_urlBox.Text());
        };

        backBtn.Click([weakThis](auto&&, auto&&) {
            auto self = weakThis.get();
            if (self && !self->_closed && self->_webview) self->_webview->GoBack();
        });
        fwdBtn.Click([weakThis](auto&&, auto&&) {
            auto self = weakThis.get();
            if (self && !self->_closed && self->_webview) self->_webview->GoForward();
        });
        refreshBtn.Click([weakThis](auto&&, auto&&) {
            auto self = weakThis.get();
            if (self && !self->_closed && self->_webview) self->_webview->Reload();
        });
        homeBtn.Click([weakThis](auto&&, auto&&) {
            auto self = weakThis.get();
            if (self && !self->_closed) self->Navigate(self->_homeUrl);
        });
        goBtn.Click([navigateFromBox](auto&&, auto&&) { navigateFromBox(); });
        _urlBox.KeyDown([navigateFromBox](auto&&, const WUX::Input::KeyRoutedEventArgs& args) {
            if (args.Key() == winrt::Windows::System::VirtualKey::Enter)
                navigateFromBox();
        });

        // Lifecycle: init WebView2 on first load; show/hide on tab switch.
        _grid.Loaded([weakThis](auto&&, auto&&) {
            auto self = weakThis.get();
            if (!self || self->_closed)
                return;
            self->_isLoaded = true;
            if (!self->_initStarted)
            {
                self->_initStarted = true;
                self->_InitWebView2();
            }
            else
            {
                self->_SyncVisibility();
            }
        });

        _grid.Unloaded([weakThis](auto&&, auto&&) {
            auto self = weakThis.get();
            if (!self || self->_closed)
                return;
            self->_isLoaded = false;
            self->_SyncVisibility();
        });

        _grid.SizeChanged([weakThis](auto&&, auto&&) {
            auto self = weakThis.get();
            if (!self || self->_closed)
                return;
            self->_UpdateBounds();
        });
        _grid.LayoutUpdated([weakThis](auto&&, auto&&) {
            auto self = weakThis.get();
            if (!self || self->_closed)
                return;
            self->_UpdateBounds();
        });
    }

    void WebViewPaneContent::_InitWebView2()
    {
        // Resolve the Terminal's top-level window to parent the WebView2 container into.
        _hostHwnd = GetActiveWindow();
        if (!_hostHwnd)
            _hostHwnd = GetForegroundWindow();
        if (_hostHwnd)
        {
            if (HWND root = GetAncestor(_hostHwnd, GA_ROOT))
            {
                _hostHwnd = root;
            }
        }
        if (!_hostHwnd)
        {
            _statusText.Text(L"Error: no host window for WebView2");
            return;
        }

        // Host WebView2 in an owned WS_POPUP window so it gets its own DWM input
        // surface above DesktopWindowContentBridge / InputSite.WindowClass and
        // stays attached to _hostHwnd in Z-order (never HWND_TOPMOST).
        if (!_containerHwnd)
        {
            EnsureWebViewHostClassRegistered();
            _containerHwnd = CreateWindowExW(
                WS_EX_TOOLWINDOW,
                kWebViewHostClassName,
                L"",
                WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                0, 0, 1, 1,
                _hostHwnd,
                nullptr,
                GetModuleHandleW(nullptr),
                nullptr);
            if (!_containerHwnd)
            {
                wchar_t msg[96];
                swprintf_s(msg, L"Failed to create WebView2 host container (err %lu)", GetLastError());
                _statusText.Text(msg);
                return;
            }
            SetWindowLongPtrW(_containerHwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            SetWindowSubclass(_hostHwnd, HostSubclassProc, reinterpret_cast<UINT_PTR>(this), 0);
        }

        // Persistent user-data folder so cookies/logins/state survive restarts.
        std::wstring userDataFolder;
        {
            wchar_t* localAppData = nullptr;
            size_t len = 0;
            if (_wdupenv_s(&localAppData, &len, L"LOCALAPPDATA") == 0 && localAppData)
            {
                userDataFolder = std::wstring(localAppData) + L"\\TabbedTerminal\\WebView2";
                free(localAppData);
            }
        }

        // Keep this object alive across the async init (the tab could close).
        auto strongThis = get_strong();
        const wchar_t* udf = userDataFolder.empty() ? nullptr : userDataFolder.c_str();

        HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
            nullptr,
            udf,
            nullptr,
            Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
                [strongThis](HRESULT result, ICoreWebView2Environment* env) -> HRESULT {
                    if (strongThis->_closed || FAILED(result) || !env)
                    {
                        if (FAILED(result) && !strongThis->_closed)
                        {
                            strongThis->_statusText.Text(L"WebView2 runtime not available.\nInstall the Microsoft Edge WebView2 Runtime.");
                        }
                        return S_OK;
                    }

                    if (!strongThis->_containerHwnd || !IsWindow(strongThis->_containerHwnd))
                    {
                        return S_OK;
                    }

                    env->CreateCoreWebView2Controller(
                        strongThis->_containerHwnd,
                        Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                            [strongThis](HRESULT result2, ICoreWebView2Controller* controller) -> HRESULT {
                                if (strongThis->_closed)
                                {
                                    return S_OK;
                                }
                                if (FAILED(result2) || !controller)
                                {
                                    wchar_t msg[96];
                                    swprintf_s(msg, L"Failed to create WebView2 controller (0x%08X)", static_cast<unsigned int>(result2));
                                    strongThis->_statusText.Text(msg);
                                    return S_OK;
                                }

                                strongThis->_controller = controller;
                                strongThis->_controller->get_CoreWebView2(strongThis->_webview.put());
                                strongThis->_ready = true;
                                strongThis->_lastBounds = RECT{ 0, 0, 0, 0 };
                                strongThis->_SyncVisibility();

                                // Update the URL box as the source changes. The
                                // handler is owned by the webview (owned by this
                                // object); guard _closed for safety.
                                if (strongThis->_webview)
                                {
                                    auto weakSelf = strongThis->get_weak();
                                    ::EventRegistrationToken token{};
                                    strongThis->_webview->add_SourceChanged(
                                        Callback<ICoreWebView2SourceChangedEventHandler>(
                                            [weakSelf](ICoreWebView2* sender, ICoreWebView2SourceChangedEventArgs*) -> HRESULT {
                                                auto self = weakSelf.get();
                                                if (!self || self->_closed)
                                                    return S_OK;
                                                wil::unique_cotaskmem_string uri;
                                                if (SUCCEEDED(sender->get_Source(&uri)) && uri)
                                                {
                                                    winrt::hstring currentUri{ uri.get() };
                                                    self->_url = currentUri;
                                                    self->_SetUrlText(currentUri);
                                                }
                                                return S_OK;
                                            }).Get(),
                                        &token);

                                    strongThis->_webview->Navigate(strongThis->_url.c_str());
                                }

                                strongThis->_statusText.Visibility(Visibility::Collapsed);
                                return S_OK;
                            }).Get());
                    return S_OK;
                }).Get());

        if (FAILED(hr))
        {
            wchar_t msg[64];
            swprintf_s(msg, L"Failed to start WebView2 (0x%08X)", static_cast<unsigned int>(hr));
            _statusText.Text(msg);
        }
    }

    void WebViewPaneContent::_UpdateBounds()
    {
        if (!_controller || !_hostHwnd)
            return;

        try
        {
            auto transform = _grid.TransformToVisual(nullptr);
            auto origin = transform.TransformPoint(Point(0, 0));
            auto size = _grid.ActualSize();

            // Offset the WebView below the URL bar (row 0).
            float urlBarHeight = 0;
            if (_grid.Children().Size() > 0)
            {
                if (auto fe = _grid.Children().GetAt(0).try_as<FrameworkElement>())
                {
                    urlBarHeight = static_cast<float>(fe.ActualHeight());
                }
            }

            float dpiScale = static_cast<float>(GetDpiForWindow(_hostHwnd)) / 96.0f;
            int x = static_cast<int>(origin.X * dpiScale);
            int y = static_cast<int>((origin.Y + urlBarHeight) * dpiScale);
            int w = static_cast<int>(size.x * dpiScale);
            int h = static_cast<int>((size.y - urlBarHeight) * dpiScale);

            if (w <= 0 || h <= 0)
                return;

            POINT screenOrigin{ x, y };
            ClientToScreen(_hostHwnd, &screenOrigin);
            RECT bounds{ screenOrigin.x, screenOrigin.y, screenOrigin.x + w, screenOrigin.y + h };
            if (bounds.left == _lastBounds.left && bounds.top == _lastBounds.top &&
                bounds.right == _lastBounds.right && bounds.bottom == _lastBounds.bottom)
            {
                return;
            }
            _lastBounds = bounds;
            if (_containerHwnd)
            {
                SetWindowPos(_containerHwnd, nullptr, screenOrigin.x, screenOrigin.y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
                _controller->put_Bounds(RECT{ 0, 0, w, h });
            }
            else
            {
                _controller->put_Bounds(RECT{ x, y, x + w, y + h });
            }
        }
        catch (...)
        {
        }
    }

    void WebViewPaneContent::_SetUrlText(const winrt::hstring& text)
    {
        if (_urlBox)
        {
            _urlBox.Text(text);
        }
    }

    void WebViewPaneContent::Navigate(const winrt::hstring& url)
    {
        std::wstring urlStr(url);
        if (urlStr.empty())
            return;
        if (urlStr.find(L"://") == std::wstring::npos)
            urlStr = L"http://" + urlStr;

        if (_webview)
        {
            _webview->Navigate(urlStr.c_str());
        }
        else
        {
            _url = winrt::hstring{ urlStr };
        }
    }

    void WebViewPaneContent::UpdateSettings(const CascadiaSettings& /*settings*/)
    {
    }

    FrameworkElement WebViewPaneContent::GetRoot()
    {
        return _grid;
    }

    Size WebViewPaneContent::MinimumSize()
    {
        return { 200, 200 };
    }

    void WebViewPaneContent::Focus(FocusState reason)
    {
        if (reason != FocusState::Unfocused && _controller)
        {
            _controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        }
    }

    void WebViewPaneContent::Close()
    {
        _closed = true;
        s_instances.erase(std::remove(s_instances.begin(), s_instances.end(), this), s_instances.end());
        if (_controller)
        {
            _controller->Close();
            _controller = nullptr;
        }
        _webview = nullptr;
        if (_hostHwnd && IsWindow(_hostHwnd))
        {
            RemoveWindowSubclass(_hostHwnd, HostSubclassProc, reinterpret_cast<UINT_PTR>(this));
        }
        if (_containerHwnd)
        {
            SetWindowLongPtrW(_containerHwnd, GWLP_USERDATA, 0);
            DestroyWindow(_containerHwnd);
            _containerHwnd = nullptr;
        }
    }

    INewContentArgs WebViewPaneContent::GetNewTerminalArgs(const BuildStartupKind /*kind*/) const
    {
        return BaseContentArgs(L"WEB:" + _url);
    }

    winrt::hstring WebViewPaneContent::Icon() const
    {
        static constexpr std::wstring_view glyph{ L"\xE774" }; // Globe
        return winrt::hstring{ glyph };
    }

    IReference<winrt::Windows::UI::Color> WebViewPaneContent::TabColor() const noexcept
    {
        return nullptr;
    }

    winrt::Windows::UI::Xaml::Media::Brush WebViewPaneContent::BackgroundBrush()
    {
        return nullptr;
    }
}
