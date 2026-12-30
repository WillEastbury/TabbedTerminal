
// Copyright (c) Microsoft Corporation.
// Licensed under the MIT license.

#include "pch.h"
#include "TerminalPage.h"

#include <TerminalCore/ControlKeyStates.hpp>
#include <TerminalThemeHelpers.h>
#include <til/hash.h>
#include <til/unicode.h>
#include <Utils.h>

#include <fstream>
#include <filesystem>
#include <thread>
#include <algorithm>
#include <cwctype>
#include <climits>
#include <map>
#include <sstream>

#include "../../types/inc/ColorFix.hpp"
#include "../../types/inc/utils.hpp"
#include "../TerminalSettingsAppAdapterLib/TerminalSettings.h"
#include "App.h"
#include "DebugTapConnection.h"
#include "MarkdownPaneContent.h"
#include "Remoting.h"
#include "ScratchpadContent.h"
#include "SettingsPaneContent.h"
#include "SnippetsPaneContent.h"
#include "WebViewPaneContent.h"
#include "Win32AppPaneContent.h"
#include "ColorPickupFlyout.h"
#include "ContainerEnumerator.h"
#include "TabRowControl.h"
#include "TerminalSettingsCache.h"

#include "LaunchPositionRequest.g.cpp"
#include "RenameWindowRequestedArgs.g.cpp"
#include "RequestMoveContentArgs.g.cpp"
#include "TerminalPage.g.cpp"

using namespace winrt;
using namespace winrt::Microsoft::Management::Deployment;
using namespace winrt::Microsoft::Terminal::Control;
using namespace winrt::Microsoft::Terminal::Settings::Model;
using namespace winrt::Microsoft::Terminal::TerminalConnection;
using namespace winrt::Microsoft::Terminal;
using namespace winrt::Windows::ApplicationModel::DataTransfer;
using namespace winrt::Windows::Foundation::Collections;
using namespace winrt::Windows::System;
using namespace winrt::Windows::UI;
using namespace winrt::Windows::UI::Core;
using namespace winrt::Windows::UI::Text;
using namespace winrt::Windows::UI::Xaml::Controls;
using namespace winrt::Windows::UI::Xaml;
using namespace winrt::Windows::UI::Xaml::Media;
using namespace ::TerminalApp;
using namespace ::Microsoft::Console;
using namespace ::Microsoft::Terminal::Core;
using namespace std::chrono_literals;

#define HOOKUP_ACTION(action) _actionDispatch->action({ this, &TerminalPage::_Handle##action });

namespace winrt
{
    namespace MUX = Microsoft::UI::Xaml;
    namespace WUX = Windows::UI::Xaml;
    using IInspectable = Windows::Foundation::IInspectable;
    using VirtualKeyModifiers = Windows::System::VirtualKeyModifiers;
}

namespace clipboard
{
    static SRWLOCK lock = SRWLOCK_INIT;

    struct ClipboardHandle
    {
        explicit ClipboardHandle(bool open) :
            _open{ open }
        {
        }

        ~ClipboardHandle()
        {
            if (_open)
            {
                ReleaseSRWLockExclusive(&lock);
                CloseClipboard();
            }
        }

        explicit operator bool() const noexcept
        {
            return _open;
        }

    private:
        bool _open = false;
    };

    ClipboardHandle open(HWND hwnd)
    {
        // Turns out, OpenClipboard/CloseClipboard are not thread-safe whatsoever,
        // and on CloseClipboard, the GetClipboardData handle may get freed.
        // The problem is that WinUI also uses OpenClipboard (through WinRT which uses OLE),
        // and so even with this mutex we can still crash randomly if you copy something via WinUI.
        // Makes you wonder how many Windows apps are subtly broken, huh.
        AcquireSRWLockExclusive(&lock);

        bool success = false;

        // OpenClipboard may fail to acquire the internal lock --> retry.
        for (DWORD sleep = 10;; sleep *= 2)
        {
            if (OpenClipboard(hwnd))
            {
                success = true;
                break;
            }
            // 10 iterations
            if (sleep > 10000)
            {
                break;
            }
            Sleep(sleep);
        }

        if (!success)
        {
            ReleaseSRWLockExclusive(&lock);
        }

        return ClipboardHandle{ success };
    }

    void write(wil::zwstring_view text, std::string_view html, std::string_view rtf)
    {
        static const auto regular = [](const UINT format, const void* src, const size_t bytes) {
            wil::unique_hglobal handle{ THROW_LAST_ERROR_IF_NULL(GlobalAlloc(GMEM_MOVEABLE, bytes)) };

            const auto locked = GlobalLock(handle.get());
            memcpy(locked, src, bytes);
            GlobalUnlock(handle.get());

            THROW_LAST_ERROR_IF_NULL(SetClipboardData(format, handle.get()));
            handle.release();
        };
        static const auto registered = [](const wchar_t* format, const void* src, size_t bytes) {
            const auto id = RegisterClipboardFormatW(format);
            if (!id)
            {
                LOG_LAST_ERROR();
                return;
            }
            regular(id, src, bytes);
        };

        EmptyClipboard();

        if (!text.empty())
        {
            // As per: https://learn.microsoft.com/en-us/windows/win32/dataxchg/standard-clipboard-formats
            //   CF_UNICODETEXT: [...] A null character signals the end of the data.
            // --> We add +1 to the length. This works because .c_str() is null-terminated.
            regular(CF_UNICODETEXT, text.c_str(), (text.size() + 1) * sizeof(wchar_t));
        }

        if (!html.empty())
        {
            registered(L"HTML Format", html.data(), html.size());
        }

        if (!rtf.empty())
        {
            registered(L"Rich Text Format", rtf.data(), rtf.size());
        }
    }

    winrt::hstring read()
    {
        // This handles most cases of pasting text as the OS converts most formats to CF_UNICODETEXT automatically.
        if (const auto handle = GetClipboardData(CF_UNICODETEXT))
        {
            const wil::unique_hglobal_locked lock{ handle };
            const auto str = static_cast<const wchar_t*>(lock.get());
            if (!str)
            {
                return {};
            }

            const auto maxLen = GlobalSize(handle) / sizeof(wchar_t);
            const auto len = wcsnlen(str, maxLen);
            return winrt::hstring{ str, gsl::narrow_cast<uint32_t>(len) };
        }

        // We get CF_HDROP when a user copied a file with Ctrl+C in Explorer and pastes that into the terminal (among others).
        if (const auto handle = GetClipboardData(CF_HDROP))
        {
            const wil::unique_hglobal_locked lock{ handle };
            const auto drop = static_cast<HDROP>(lock.get());
            if (!drop)
            {
                return {};
            }

            const auto cap = DragQueryFileW(drop, 0, nullptr, 0);
            if (cap == 0)
            {
                return {};
            }

            auto buffer = winrt::impl::hstring_builder{ cap };
            const auto len = DragQueryFileW(drop, 0, buffer.data(), cap + 1);
            if (len == 0)
            {
                return {};
            }

            return buffer.to_hstring();
        }

        return {};
    }
} // namespace clipboard

namespace winrt::TerminalApp::implementation
{
    TerminalPage::TerminalPage(TerminalApp::WindowProperties properties, const TerminalApp::ContentManager& manager) :
        _tabs{ winrt::single_threaded_observable_vector<TerminalApp::Tab>() },
        _mruTabs{ winrt::single_threaded_observable_vector<TerminalApp::Tab>() },
        _manager{ manager },
        _hostingHwnd{},
        _WindowProperties{ std::move(properties) }
    {
        InitializeComponent();
        _WindowProperties.PropertyChanged({ get_weak(), &TerminalPage::_windowPropertyChanged });
    }

    // Method Description:
    // - implements the IInitializeWithWindow interface from shobjidl_core.
    // - We're going to use this HWND as the owner for the ConPTY windows, via
    //   ConptyConnection::ReparentWindow. We need this for applications that
    //   call GetConsoleWindow, and attempt to open a MessageBox for the
    //   console. By marking the conpty windows as owned by the Terminal HWND,
    //   the message box will be owned by the Terminal window as well.
    //   - see GH#2988
    HRESULT TerminalPage::Initialize(HWND hwnd)
    {
        if (!_hostingHwnd.has_value())
        {
            // GH#13211 - if we haven't yet set the owning hwnd, reparent all the controls now.
            for (const auto& tab : _tabs)
            {
                if (auto tabImpl{ _GetTabImpl(tab) })
                {
                    tabImpl->GetRootPane()->WalkTree([&](auto&& pane) {
                        if (const auto& term{ pane->GetTerminalControl() })
                        {
                            term.OwningHwnd(reinterpret_cast<uint64_t>(hwnd));
                        }
                    });
                }
                // We don't need to worry about resetting the owning hwnd for the
                // SUI here. GH#13211 only repros for a defterm connection, where
                // the tab is spawned before the window is created. It's not
                // possible to make a SUI tab like that, before the window is
                // created. The SUI could be spawned as a part of a window restore,
                // but that would still work fine. The window would be created
                // before restoring previous tabs in that scenario.
            }
        }

        _hostingHwnd = hwnd;
        return S_OK;
    }

    // INVARIANT: This needs to be called on OUR UI thread!
    void TerminalPage::SetSettings(CascadiaSettings settings, bool needRefreshUI)
    {
        assert(Dispatcher().HasThreadAccess());
        if (_settings == nullptr)
        {
            // Create this only on the first time we load the settings.
            _terminalSettingsCache = std::make_shared<TerminalSettingsCache>(settings);
        }
        _settings = settings;

        // Make sure to call SetCommands before _RefreshUIForSettingsReload.
        // SetCommands will make sure the KeyChordText of Commands is updated, which needs
        // to happen before the Settings UI is reloaded and tries to re-read those values.
        if (const auto p = CommandPaletteElement())
        {
            p.SetActionMap(_settings.ActionMap());
        }

        if (needRefreshUI)
        {
            _RefreshUIForSettingsReload();
        }

        // Upon settings update we reload the system settings for scrolling as well.
        // TODO: consider reloading this value periodically.
        _systemRowsToScroll = _ReadSystemRowsToScroll();
    }

    bool TerminalPage::IsRunningElevated() const noexcept
    {
        // GH#2455 - Make sure to try/catch calls to Application::Current,
        // because that _won't_ be an instance of TerminalApp::App in the
        // LocalTests
        try
        {
            return Application::Current().as<TerminalApp::App>().Logic().IsRunningElevated();
        }
        CATCH_LOG();
        return false;
    }
    bool TerminalPage::CanDragDrop() const noexcept
    {
        try
        {
            return Application::Current().as<TerminalApp::App>().Logic().CanDragDrop();
        }
        CATCH_LOG();
        return true;
    }

    void TerminalPage::Create()
    {
        // Hookup the key bindings
        _HookupKeyBindings(_settings.ActionMap());

        _tabContent = this->TabContent();
        _tabRow = this->TabRow();
        _tabView = _tabRow.TabView();
        _verticalTabListView = this->VerticalTabListView();
        _rearranging = false;

        _LoadSidebarPreferences();
        _initializingSidebarControls = true;
        if (auto groupCombo = this->SidebarGroupByCombo())
        {
            groupCombo.SelectedIndex(static_cast<int>(_sidebarGroupMode));
        }
        if (auto sortCombo = this->SidebarSortByCombo())
        {
            sortCombo.SelectedIndex(static_cast<int>(_sidebarSortMode));
        }
        _initializingSidebarControls = false;
        _UpdateSidebarModeUI();

        if (auto chatBtn = this->ChatGptButton())
        {
            auto weakThis = get_weak();
            auto menu = WUX::Controls::MenuFlyout();

            auto addChatMenuItem = [](WUX::Controls::MenuFlyout& target, const wchar_t* text, const wchar_t* glyph, std::function<void()> onClick) {
                auto mi = WUX::Controls::MenuFlyoutItem();
                mi.Text(text);
                WUX::Controls::FontIcon ic;
                ic.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
                ic.Glyph(glyph);
                mi.Icon(ic);
                mi.Click([onClick = std::move(onClick)](auto&&, auto&&) { onClick(); });
                target.Items().Append(mi);
            };
            auto addSubMenuItem = [](WUX::Controls::MenuFlyoutSubItem& sub, const wchar_t* text, std::function<void()> onClick) {
                auto mi = WUX::Controls::MenuFlyoutItem();
                mi.Text(text);
                mi.Click([onClick = std::move(onClick)](auto&&, auto&&) { onClick(); });
                sub.Items().Append(mi);
            };

            addChatMenuItem(menu, L"New AI Prompt...", L"\xE8BD", [weakThis]() {
                if (auto p = weakThis.get()) p->_ShowChatGptPromptOverlay();
            });

            auto launchTabSub = WUX::Controls::MenuFlyoutSubItem();
            launchTabSub.Text(L"Launch Site (Tab)");
            WUX::Controls::FontIcon tabSubIcon;
            tabSubIcon.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
            tabSubIcon.Glyph(L"\xE774");
            launchTabSub.Icon(tabSubIcon);

            auto launchExtSub = WUX::Controls::MenuFlyoutSubItem();
            launchExtSub.Text(L"Launch Site (Browser)");
            WUX::Controls::FontIcon extSubIcon;
            extSubIcon.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
            extSubIcon.Glyph(L"\xE8A7");
            launchExtSub.Icon(extSubIcon);

            struct SiteEntry { const wchar_t* name; const wchar_t* url; };
            static constexpr SiteEntry kSites[] = {
                { L"ChatGPT", L"https://chatgpt.com/" },
                { L"Claude", L"https://claude.ai/new" },
                { L"Gemini", L"https://gemini.google.com/app" },
                { L"Grok", L"https://grok.com/" },
                { L"Perplexity", L"https://www.perplexity.ai/" },
                { L"Copilot", L"https://copilot.microsoft.com/" },
            };
            for (size_t i = 0; i < std::size(kSites); ++i)
            {
                addSubMenuItem(launchTabSub, kSites[i].name, [weakThis, i]() {
                    if (auto p = weakThis.get())
                    {
                        p->_selectedAiChatProvider = i;
                        p->_OpenAiChatTab(i);
                    }
                });
                const std::wstring siteUrl = kSites[i].url;
                addSubMenuItem(launchExtSub, kSites[i].name, [weakThis, siteUrl]() {
                    if (auto p = weakThis.get()) p->_OpenExternalBrowser(siteUrl);
                });
            }
            menu.Items().Append(launchTabSub);
            menu.Items().Append(launchExtSub);

            addChatMenuItem(menu, L"Configure Prompt Templates...", L"\xE70F", [weakThis]() {
                if (auto p = weakThis.get()) p->_ShowChatGptTemplatesOverlay();
            });
            menu.Items().Append(WUX::Controls::MenuFlyoutSeparator());
            addChatMenuItem(menu, L"Chat about all open issues", L"\xE946", [weakThis]() {
                if (auto p = weakThis.get()) p->_ChatAboutAllOpenIssues();
            });
            addChatMenuItem(menu, L"Chat about unmerged PRs", L"\xE8F1", [weakThis]() {
                if (auto p = weakThis.get()) p->_ChatAboutUnmergedPrs();
            });

            chatBtn.ContextFlyout(menu);
        }

        const auto canDragDrop = CanDragDrop();

        _tabView.CanReorderTabs(canDragDrop);
        _tabView.CanDragTabs(canDragDrop);
        _tabView.TabDragStarting({ get_weak(), &TerminalPage::_TabDragStarted });
        _tabView.TabDragCompleted({ get_weak(), &TerminalPage::_TabDragCompleted });

        auto tabRowImpl = winrt::get_self<implementation::TabRowControl>(_tabRow);
        _newTabButton = tabRowImpl->NewTabButton();

        // Apply the tab position setting (top/left/right)
        _ApplyTabPosition();

        _ScheduleStartupTelemetrySettle();

        _LoadQuickPrompts();
        _RebuildQuickPromptBar();

        _updateThemeColors();

        // Initialize the state of the CloseButtonOverlayMode property of
        // our TabView, to match the tab.showCloseButton property in the theme.
        if (const auto theme = _settings.GlobalSettings().CurrentTheme())
        {
            const auto visibility = theme.Tab() ? theme.Tab().ShowCloseButton() : Settings::Model::TabCloseButtonVisibility::Always;

            _tabItemMiddleClickHookEnabled = visibility == Settings::Model::TabCloseButtonVisibility::Never;

            switch (visibility)
            {
            case Settings::Model::TabCloseButtonVisibility::Never:
                _tabView.CloseButtonOverlayMode(MUX::Controls::TabViewCloseButtonOverlayMode::Auto);
                break;
            case Settings::Model::TabCloseButtonVisibility::Hover:
                _tabView.CloseButtonOverlayMode(MUX::Controls::TabViewCloseButtonOverlayMode::OnPointerOver);
                break;
            default:
                _tabView.CloseButtonOverlayMode(MUX::Controls::TabViewCloseButtonOverlayMode::Always);
                break;
            }
        }

        // Hookup our event handlers to the ShortcutActionDispatch
        _RegisterActionCallbacks();

        //Event Bindings (Early)
        _newTabButton.Click([weakThis{ get_weak() }](auto&&, auto&&) {
            if (auto page{ weakThis.get() })
            {
                TraceLoggingWrite(
                    g_hTerminalAppProvider,
                    "NewTabMenuDefaultButtonClicked",
                    TraceLoggingDescription("Event emitted when the default button from the new tab split button is invoked"),
                    TraceLoggingValue(page->NumberOfTabs(), "TabCount", "The count of tabs currently opened in this window"),
                    TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
                    TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));

                // Launch the TUI launcher instead of the default profile
                NewTerminalArgs args;
                args.Commandline(winrt::hstring{ L"wt-launch.cmd" });
                args.TabTitle(winrt::hstring{ L"New Tab" });
                page->_OpenNewTerminalViaDropdown(args);
            }
        });
        _newTabButton.Drop({ get_weak(), &TerminalPage::_NewTerminalByDrop });
        _tabView.SelectionChanged({ this, &TerminalPage::_OnTabSelectionChanged });
        _tabView.TabCloseRequested({ this, &TerminalPage::_OnTabCloseRequested });
        _tabView.TabItemsChanged({ this, &TerminalPage::_OnTabItemsChanged });

        _tabView.TabDragStarting({ this, &TerminalPage::_onTabDragStarting });
        _tabView.TabStripDragOver({ this, &TerminalPage::_onTabStripDragOver });
        _tabView.TabStripDrop({ this, &TerminalPage::_onTabStripDrop });
        _tabView.TabDroppedOutside({ this, &TerminalPage::_onTabDroppedOutside });

        _CreateNewTabFlyout();

        _UpdateTabWidthMode();

        // Settings AllowDependentAnimations will affect whether animations are
        // enabled application-wide, so we don't need to check it each time we
        // want to create an animation.
        WUX::Media::Animation::Timeline::AllowDependentAnimations(!_settings.GlobalSettings().DisableAnimations());

        // Once the page is actually laid out on the screen, trigger all our
        // startup actions. Things like Panes need to know at least how big the
        // window will be, so they can subdivide that space.
        //
        // _OnFirstLayout will remove this handler so it doesn't get called more than once.
        _layoutUpdatedRevoker = _tabContent.LayoutUpdated(winrt::auto_revoke, { this, &TerminalPage::_OnFirstLayout });

        _isAlwaysOnTop = _settings.GlobalSettings().AlwaysOnTop();
        _showTabsFullscreen = _settings.GlobalSettings().ShowTabsFullscreen();

        // DON'T set up Toasts/TeachingTips here. They should be loaded and
        // initialized the first time they're opened, in whatever method opens
        // them.

        _tabRow.ShowElevationShield(IsRunningElevated() && _settings.GlobalSettings().ShowAdminShield());

        _adjustProcessPriorityThrottled = std::make_shared<ThrottledFunc<>>(
            DispatcherQueue::GetForCurrentThread(),
            til::throttled_func_options{
                .delay = std::chrono::milliseconds{ 100 },
                .debounce = true,
                .trailing = true,
            },
            [=]() {
                _adjustProcessPriority();
            });
    }

    Windows::UI::Xaml::Automation::Peers::AutomationPeer TerminalPage::OnCreateAutomationPeer()
    {
        return Automation::Peers::FrameworkElementAutomationPeer(*this);
    }

    // Method Description:
    // - This is a bit of trickiness: If we're running unelevated, and the user
    //   passed in only --elevate actions, the we don't _actually_ want to
    //   restore the layouts here. We're not _actually_ about to create the
    //   window. We're simply going to toss the commandlines
    // Arguments:
    // - <none>
    // Return Value:
    // - true if we're not elevated but all relevant pane-spawning actions are elevated
    bool TerminalPage::ShouldImmediatelyHandoffToElevated(const CascadiaSettings& settings) const
    {
        if (_startupActions.empty() || _startupConnection || IsRunningElevated())
        {
            // No point in handing off if we got no startup actions, or we're already elevated.
            // Also, we shouldn't need to elevate handoff ConPTY connections.
            assert(!_startupConnection);
            return false;
        }

        // Check that there's at least one action that's not just an elevated newTab action.
        for (const auto& action : _startupActions)
        {
            // Only new terminal panes will be requesting elevation.
            NewTerminalArgs newTerminalArgs{ nullptr };

            if (action.Action() == ShortcutAction::NewTab)
            {
                const auto& args{ action.Args().try_as<NewTabArgs>() };
                if (args)
                {
                    newTerminalArgs = args.ContentArgs().try_as<NewTerminalArgs>();
                }
                else
                {
                    // This was a nt action that didn't have any args. The default
                    // profile may want to be elevated, so don't just early return.
                }
            }
            else if (action.Action() == ShortcutAction::SplitPane)
            {
                const auto& args{ action.Args().try_as<SplitPaneArgs>() };
                if (args)
                {
                    newTerminalArgs = args.ContentArgs().try_as<NewTerminalArgs>();
                }
                else
                {
                    // This was a nt action that didn't have any args. The default
                    // profile may want to be elevated, so don't just early return.
                }
            }
            else
            {
                // This was not a new tab or split pane action.
                // This doesn't affect the outcome
                continue;
            }

            // It's possible that newTerminalArgs is null here.
            // GetProfileForArgs should be resilient to that.
            const auto profile{ settings.GetProfileForArgs(newTerminalArgs) };
            if (profile.Elevate())
            {
                continue;
            }

            // The profile didn't want to be elevated, and we aren't elevated.
            // We're going to open at least one tab, so return false.
            return false;
        }
        return true;
    }

    // Method Description:
    // - Escape hatch for immediately dispatching requests to elevated windows
    //   when first launched. At this point in startup, the window doesn't exist
    //   yet, XAML hasn't been started, but we need to dispatch these actions.
    //   We can't just go through ProcessStartupActions, because that processes
    //   the actions async using the XAML dispatcher (which doesn't exist yet)
    // - DON'T CALL THIS if you haven't already checked
    //   ShouldImmediatelyHandoffToElevated. If you're thinking about calling
    //   this outside of the one place it's used, that's probably the wrong
    //   solution.
    // Arguments:
    // - settings: the settings we should use for dispatching these actions. At
    //   this point in startup, we hadn't otherwise been initialized with these,
    //   so use them now.
    // Return Value:
    // - <none>
    void TerminalPage::HandoffToElevated(const CascadiaSettings& settings)
    {
        if (_startupActions.empty())
        {
            return;
        }

        // Hookup our event handlers to the ShortcutActionDispatch
        _settings = settings;
        _HookupKeyBindings(_settings.ActionMap());
        _RegisterActionCallbacks();

        for (const auto& action : _startupActions)
        {
            // only process new tabs and split panes. They're all going to the elevated window anyways.
            if (action.Action() == ShortcutAction::NewTab || action.Action() == ShortcutAction::SplitPane)
            {
                _actionDispatch->DoAction(action);
            }
        }
    }

    safe_void_coroutine TerminalPage::_NewTerminalByDrop(const Windows::Foundation::IInspectable&, winrt::Windows::UI::Xaml::DragEventArgs e)
    try
    {
        const auto data = e.DataView();
        if (!data.Contains(StandardDataFormats::StorageItems()))
        {
            co_return;
        }

        const auto weakThis = get_weak();
        const auto items = co_await data.GetStorageItemsAsync();
        const auto strongThis = weakThis.get();
        if (!strongThis)
        {
            co_return;
        }

        TraceLoggingWrite(
            g_hTerminalAppProvider,
            "NewTabByDragDrop",
            TraceLoggingDescription("Event emitted when the user drag&drops onto the new tab button"),
            TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
            TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));

        for (const auto& item : items)
        {
            auto directory = item.Path();

            std::filesystem::path path(std::wstring_view{ directory });
            if (!std::filesystem::is_directory(path))
            {
                directory = winrt::hstring{ path.parent_path().native() };
            }

            NewTerminalArgs args;
            args.StartingDirectory(directory);
            _OpenNewTerminalViaDropdown(args);
        }
    }
    CATCH_LOG()

    // Method Description:
    // - This method is called once command palette action was chosen for dispatching
    //   We'll use this event to dispatch this command.
    // Arguments:
    // - command - command to dispatch
    // Return Value:
    // - <none>
    void TerminalPage::_OnDispatchCommandRequested(const IInspectable& sender, const Microsoft::Terminal::Settings::Model::Command& command)
    {
        const auto& actionAndArgs = command.ActionAndArgs();
        _actionDispatch->DoAction(sender, actionAndArgs);
    }

    // Method Description:
    // - This method is called once command palette command line was chosen for execution
    //   We'll use this event to create a command line execution command and dispatch it.
    // Arguments:
    // - command - command to dispatch
    // Return Value:
    // - <none>
    void TerminalPage::_OnCommandLineExecutionRequested(const IInspectable& /*sender*/, const winrt::hstring& commandLine)
    {
        ExecuteCommandlineArgs args{ commandLine };
        ActionAndArgs actionAndArgs{ ShortcutAction::ExecuteCommandline, args };
        _actionDispatch->DoAction(actionAndArgs);
    }

    // Method Description:
    // - This method is called once on startup, on the first LayoutUpdated event.
    //   We'll use this event to know that we have an ActualWidth and
    //   ActualHeight, so we can now attempt to process our list of startup
    //   actions.
    // - We'll remove this event handler when the event is first handled.
    // - If there are no startup actions, we'll open a single tab with the
    //   default profile.
    // Arguments:
    // - <unused>
    // Return Value:
    // - <none>
    void TerminalPage::_OnFirstLayout(const IInspectable& /*sender*/, const IInspectable& /*eventArgs*/)
    {
        // Only let this succeed once.
        _layoutUpdatedRevoker.revoke();

        // This event fires every time the layout changes, but it is always the
        // last one to fire in any layout change chain. That gives us great
        // flexibility in finding the right point at which to initialize our
        // renderer (and our terminal). Any earlier than the last layout update
        // and we may not know the terminal's starting size.
        if (_startupState == StartupState::NotInitialized)
        {
            _startupState = StartupState::InStartup;

            if (_startupConnection)
            {
                CreateTabFromConnection(std::move(_startupConnection));
            }
            else if (!_startupActions.empty())
            {
                ProcessStartupActions(std::move(_startupActions));
            }

            _CompleteInitialization();
        }
    }

    // Method Description:
    // - Process all the startup actions in the provided list of startup
    //   actions. We'll do this all at once here.
    // Arguments:
    // - actions: a winrt vector of actions to process. Note that this must NOT
    //   be an IVector&, because we need the collection to be accessible on the
    //   other side of the co_await.
    // - initial: if true, we're parsing these args during startup, and we
    //   should fire an Initialized event.
    // - cwd: If not empty, we should try switching to this provided directory
    //   while processing these actions. This will allow something like `wt -w 0
    //   nt -d .` from inside another directory to work as expected.
    // Return Value:
    // - <none>
    safe_void_coroutine TerminalPage::ProcessStartupActions(std::vector<ActionAndArgs> actions, const winrt::hstring cwd, const winrt::hstring env)
    {
        const auto strong = get_strong();

        // If the caller provided a CWD, "switch" to that directory, then switch
        // back once we're done.
        auto originalVirtualCwd{ _WindowProperties.VirtualWorkingDirectory() };
        auto originalVirtualEnv{ _WindowProperties.VirtualEnvVars() };
        auto restoreCwd = wil::scope_exit([&]() {
            if (!cwd.empty())
            {
                // ignore errors, we'll just power on through. We'd rather do
                // something rather than fail silently if the directory doesn't
                // actually exist.
                _WindowProperties.VirtualWorkingDirectory(originalVirtualCwd);
                _WindowProperties.VirtualEnvVars(originalVirtualEnv);
            }
        });
        if (!cwd.empty())
        {
            _WindowProperties.VirtualWorkingDirectory(cwd);
            _WindowProperties.VirtualEnvVars(env);
        }

        // The current TerminalWindow & TerminalPage architecture is rather instable
        // and fails to start up if the first tab isn't created synchronously.
        //
        // While that's a fair assumption in on itself, simultaneously WinUI will
        // not assign tab contents a size if they're not shown at least once,
        // which we need however in order to initialize ControlCore with a size.
        //
        // So, we do two things here:
        // * DO NOT suspend if this is the first tab.
        // * DO suspend between the creation of panes (or tabs) in order to allow
        //   WinUI to layout the new controls and for ControlCore to get a size.
        //
        // This same logic is also applied to CreateTabFromConnection.
        //
        // See GH#13136.
        auto suspend = _tabs.Size() > 0;

        for (size_t i = 0; i < actions.size(); ++i)
        {
            if (suspend)
            {
                co_await wil::resume_foreground(Dispatcher(), CoreDispatcherPriority::Low);
            }

            _actionDispatch->DoAction(actions[i]);
            suspend = true;
        }

        // GH#6586: now that we're done processing all startup commands,
        // focus the active control. This will work as expected for both
        // commandline invocations and for `wt` action invocations.
        if (const auto& tabImpl{ _GetFocusedTabImpl() })
        {
            if (const auto& content{ tabImpl->GetActiveContent() })
            {
                content.Focus(FocusState::Programmatic);
            }
        }
    }

    safe_void_coroutine TerminalPage::CreateTabFromConnection(ITerminalConnection connection)
    {
        const auto strong = get_strong();

        // This is the exact same logic as in ProcessStartupActions.
        if (_tabs.Size() > 0)
        {
            co_await wil::resume_foreground(Dispatcher(), CoreDispatcherPriority::Low);
        }

        NewTerminalArgs newTerminalArgs;

        if (const auto conpty = connection.try_as<ConptyConnection>())
        {
            newTerminalArgs.Commandline(conpty.Commandline());
            newTerminalArgs.TabTitle(conpty.StartingTitle());
        }

        // GH #12370: We absolutely cannot allow a defterm connection to
        // auto-elevate. Defterm doesn't work for elevated scenarios in the
        // first place. If we try accepting the connection, the spawning an
        // elevated version of the Terminal with that profile... that's a
        // recipe for disaster. We won't ever open up a tab in this window.
        newTerminalArgs.Elevate(false);

        const auto newPane = _MakePane(newTerminalArgs, nullptr, std::move(connection));
        newPane->WalkTree([](const auto& pane) {
            pane->FinalizeConfigurationGivenDefault();
        });
        _CreateNewTabFromPane(newPane);
    }

    // Method Description:
    // - Perform and steps that need to be done once our initial state is all
    //   set up. This includes entering fullscreen mode and firing our
    //   Initialized event.
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    safe_void_coroutine TerminalPage::_CompleteInitialization()
    {
        _startupState = StartupState::Initialized;

        // GH#632 - It's possible that the user tried to create the terminal
        // with only one tab, with only an elevated profile. If that happens,
        // we'll create _another_ process to host the elevated version of that
        // profile. This can happen from the jumplist, or if the default profile
        // is `elevate:true`, or from the commandline.
        //
        // However, we need to make sure to close this window in that scenario.
        // Since there aren't any _tabs_ in this window, we won't ever get a
        // closed event. So do it manually.
        //
        // GH#12267: Make sure that we don't instantly close ourselves when
        // we're readying to accept a defterm connection. In that case, we don't
        // have a tab yet, but will once we're initialized.
        if (_tabs.Size() == 0)
        {
            CloseWindowRequested.raise(*this, nullptr);
            co_return;
        }
        else
        {
            // GH#11561: When we start up, our window is initially just a frame
            // with a transparent content area. We're gonna do all this startup
            // init on the UI thread, so the UI won't actually paint till it's
            // all done. This results in a few frames where the frame is
            // visible, before the page paints for the first time, before any
            // tabs appears, etc.
            //
            // To mitigate this, we're gonna wait for the UI thread to finish
            // everything it's gotta do for the initial init, and _then_ fire
            // our Initialized event. By waiting for everything else to finish
            // (CoreDispatcherPriority::Low), we let all the tabs and panes
            // actually get created. In the window layer, we're gonna cloak the
            // window till this event is fired, so we don't actually see this
            // frame until we're actually all ready to go.
            //
            // This will result in the window seemingly not loading as fast, but
            // it will actually take exactly the same amount of time before it's
            // usable.
            //
            // We also experimented with drawing a solid BG color before the
            // initialization is finished. However, there are still a few frames
            // after the frame is displayed before the XAML content first draws,
            // so that didn't actually resolve any issues.
            Dispatcher().RunAsync(CoreDispatcherPriority::Low, [weak = get_weak()]() {
                if (auto self{ weak.get() })
                {
                    self->Initialized.raise(*self, nullptr);
                }
            });
        }
    }

    // Method Description:
    // - Show a dialog with "About" information. Displays the app's Display
    //   Name, version, getting started link, source code link, documentation link, release
    //   Notes link, send feedback link and privacy policy link.
    void TerminalPage::_ShowAboutDialog()
    {
        _ShowDialogHelper(L"AboutDialog");
    }

    void TerminalPage::_ShowContainerPickerDialog()
    {
        // Enumerate containers on a background thread, then show the dialog
        auto weakThis = get_weak();

        Dispatcher().RunAsync(CoreDispatcherPriority::Normal, [weakThis]() {
            auto self = weakThis.get();
            if (!self)
                return;

            auto containers = ContainerEnumerator::EnumerateAll();

            // Build a list of display items for the ListView
            auto items = winrt::single_threaded_observable_vector<IInspectable>();
            for (const auto& c : containers)
            {
                auto props = winrt::Windows::Foundation::Collections::PropertySet();
                props.Insert(L"Name", winrt::box_value(winrt::hstring(c.name)));
                props.Insert(L"Image", winrt::box_value(winrt::hstring(c.image)));
                props.Insert(L"State", winrt::box_value(winrt::hstring(c.state)));
                props.Insert(L"Provider", winrt::box_value(winrt::hstring(
                    c.provider == ContainerProvider::Docker ? L"Docker" : L"Hyper-V")));
                props.Insert(L"Id", winrt::box_value(winrt::hstring(c.id)));
                props.Insert(L"ProviderType", winrt::box_value(static_cast<int32_t>(c.provider)));
                items.Append(props);
            }

            // Store items for the click handler
            self->_containerItems = std::move(containers);

            if (auto listView = self->ContainerListView())
            {
                listView.ItemsSource(items);
            }

            if (auto noResults = self->ContainerPickerNoResults())
            {
                noResults.Visibility(containers.empty() ? Visibility::Visible : Visibility::Collapsed);
            }

            self->_ShowDialogHelper(L"ContainerPickerDialog");
        });
    }

    void TerminalPage::_ContainerPickerConnectClick(
        const WUX::Controls::ContentDialog& /*sender*/,
        const WUX::Controls::ContentDialogButtonClickEventArgs& /*args*/)
    {
        if (auto listView = ContainerListView())
        {
            auto selectedIndex = listView.SelectedIndex();
            if (selectedIndex >= 0 && static_cast<size_t>(selectedIndex) < _containerItems.size())
            {
                const auto& container = _containerItems[selectedIndex];

                // If the container is stopped, start it first
                if (container.state != L"running" && container.state != L"Running")
                {
                    ContainerEnumerator::StartContainer(container);
                }

                auto cmdline = ContainerEnumerator::BuildExecCommand(container);

                // Use ExecuteCommandline to open a new tab with the container command
                auto commandLine = L"new-tab --title \"" + container.name + L"\" -- " + cmdline;
                ExecuteCommandlineArgs execArgs{ winrt::hstring(commandLine) };
                ActionAndArgs actionAndArgs{ ShortcutAction::ExecuteCommandline, execArgs };
                _actionDispatch->DoAction(actionAndArgs);
            }
        }
    }

    void TerminalPage::_ContainerPickerStartClick(
        const WUX::Controls::ContentDialog& /*sender*/,
        const WUX::Controls::ContentDialogButtonClickEventArgs& /*args*/)
    {
        // Start the selected container without connecting
        if (auto listView = ContainerListView())
        {
            auto selectedIndex = listView.SelectedIndex();
            if (selectedIndex >= 0 && static_cast<size_t>(selectedIndex) < _containerItems.size())
            {
                const auto& container = _containerItems[selectedIndex];
                ContainerEnumerator::StartContainer(container);
                // Re-show the dialog with updated state
                _ShowContainerPickerDialog();
            }
        }
    }

    void TerminalPage::_ContainerPickerCreateClick(
        const winrt::Windows::Foundation::IInspectable& /*sender*/,
        const WUX::RoutedEventArgs& /*args*/)
    {
        if (auto textBox = ContainerImageTextBox())
        {
            auto imageName = textBox.Text();
            if (!imageName.empty())
            {
                auto imageStr = std::wstring(imageName);
                // Create and start the container, then connect
                if (ContainerEnumerator::CreateAndStartContainer(imageStr))
                {
                    // Re-enumerate to find the new container and connect
                    auto containers = ContainerEnumerator::EnumerateDocker();
                    if (!containers.empty())
                    {
                        // Connect to the most recently created container (first in list)
                        const auto& container = containers.front();
                        auto cmdline = ContainerEnumerator::BuildExecCommand(container);
                        auto commandLine = L"new-tab --title \"" + container.name + L"\" -- " + cmdline;
                        ExecuteCommandlineArgs execArgs{ winrt::hstring(commandLine) };
                        ActionAndArgs actionAndArgs{ ShortcutAction::ExecuteCommandline, execArgs };
                        _actionDispatch->DoAction(actionAndArgs);
                    }
                }
            }
        }
    }

    void TerminalPage::_ContainerPickerSelectionChanged(
        const winrt::Windows::Foundation::IInspectable& /*sender*/,
        const WUX::Controls::SelectionChangedEventArgs& /*args*/)
    {
        // Update the secondary button text based on whether the selected container is stopped
        if (auto dialog = FindName(L"ContainerPickerDialog").try_as<WUX::Controls::ContentDialog>())
        {
            if (auto listView = ContainerListView())
            {
                auto selectedIndex = listView.SelectedIndex();
                if (selectedIndex >= 0 && static_cast<size_t>(selectedIndex) < _containerItems.size())
                {
                    const auto& container = _containerItems[selectedIndex];
                    bool isStopped = (container.state != L"running" && container.state != L"Running");
                    dialog.IsSecondaryButtonEnabled(isStopped);
                }
            }
        }
    }

    winrt::hstring TerminalPage::ApplicationDisplayName()
    {
        return CascadiaSettings::ApplicationDisplayName();
    }

    winrt::hstring TerminalPage::ApplicationVersion()
    {
        return CascadiaSettings::ApplicationVersion();
    }

    // Method Description:
    // - Helper to show a content dialog
    // - We only open a content dialog if there isn't one open already
    winrt::Windows::Foundation::IAsyncOperation<ContentDialogResult> TerminalPage::_ShowDialogHelper(const std::wstring_view& name)
    {
        if (auto presenter{ _dialogPresenter.get() })
        {
            co_return co_await presenter.ShowDialog(FindName(name).try_as<WUX::Controls::ContentDialog>());
        }
        co_return ContentDialogResult::None;
    }

    // Method Description:
    // - Displays a dialog to warn the user that they are about to close all open windows.
    //   Once the user clicks the OK button, shut down the application.
    //   If cancel is clicked, the dialog will close.
    // - Only one dialog can be visible at a time. If another dialog is visible
    //   when this is called, nothing happens. See _ShowDialog for details
    winrt::Windows::Foundation::IAsyncOperation<ContentDialogResult> TerminalPage::_ShowQuitDialog()
    {
        return _ShowDialogHelper(L"QuitDialog");
    }

    // Method Description:
    // - Displays a dialog for warnings found while closing the terminal app using
    //   key binding with multiple tabs opened. Display messages to warn user
    //   that more than 1 tab is opened, and once the user clicks the OK button, remove
    //   all the tabs and shut down and app. If cancel is clicked, the dialog will close
    // - Only one dialog can be visible at a time. If another dialog is visible
    //   when this is called, nothing happens. See _ShowDialog for details
    winrt::Windows::Foundation::IAsyncOperation<ContentDialogResult> TerminalPage::_ShowCloseWarningDialog()
    {
        return _ShowDialogHelper(L"CloseAllDialog");
    }

    // Method Description:
    // - Displays a dialog for warnings found while closing the terminal tab marked as read-only
    winrt::Windows::Foundation::IAsyncOperation<ContentDialogResult> TerminalPage::_ShowCloseReadOnlyDialog()
    {
        return _ShowDialogHelper(L"CloseReadOnlyDialog");
    }

    // Method Description:
    // - Displays a dialog to warn the user about the fact that the text that
    //   they are trying to paste contains the "new line" character which can
    //   have the effect of starting commands without the user's knowledge if
    //   it is pasted on a shell where the "new line" character marks the end
    //   of a command.
    // - Only one dialog can be visible at a time. If another dialog is visible
    //   when this is called, nothing happens. See _ShowDialog for details
    winrt::Windows::Foundation::IAsyncOperation<ContentDialogResult> TerminalPage::_ShowMultiLinePasteWarningDialog()
    {
        return _ShowDialogHelper(L"MultiLinePasteDialog");
    }

    // Method Description:
    // - Displays a dialog to warn the user about the fact that the text that
    //   they are trying to paste is very long, in case they did not mean to
    //   paste it but pressed the paste shortcut by accident.
    // - Only one dialog can be visible at a time. If another dialog is visible
    //   when this is called, nothing happens. See _ShowDialog for details
    winrt::Windows::Foundation::IAsyncOperation<ContentDialogResult> TerminalPage::_ShowLargePasteWarningDialog()
    {
        return _ShowDialogHelper(L"LargePasteDialog");
    }

    // Method Description:
    // - Builds the flyout (dropdown) attached to the new tab button, and
    //   attaches it to the button. Populates the flyout with one entry per
    //   Profile, displaying the profile's name. Clicking each flyout item will
    //   open a new tab with that profile.
    //   Below the profiles are the static menu items: settings, command palette
    void TerminalPage::_CreateNewTabFlyout()
    {
        auto newTabFlyout = WUX::Controls::MenuFlyout{};
        newTabFlyout.Placement(WUX::Controls::Primitives::FlyoutPlacementMode::BottomEdgeAlignedLeft);

        // Create profile entries from the NewTabMenu configuration using a
        // recursive helper function. This returns a std::vector of FlyoutItemBases,
        // that we then add to our Flyout.
        auto entries = _settings.GlobalSettings().NewTabMenu();
        auto items = _CreateNewTabFlyoutItems(entries);
        for (const auto& item : items)
        {
            newTabFlyout.Items().Append(item);
        }

        // add menu separator
        auto separatorItem = WUX::Controls::MenuFlyoutSeparator{};
        newTabFlyout.Items().Append(separatorItem);

        // add static items
        {
            // Create the settings button.
            auto settingsItem = WUX::Controls::MenuFlyoutItem{};
            settingsItem.Text(RS_(L"SettingsMenuItem"));
            const auto settingsToolTip = RS_(L"SettingsToolTip");

            WUX::Controls::ToolTipService::SetToolTip(settingsItem, box_value(settingsToolTip));
            Automation::AutomationProperties::SetHelpText(settingsItem, settingsToolTip);

            WUX::Controls::SymbolIcon ico{};
            ico.Symbol(WUX::Controls::Symbol::Setting);
            settingsItem.Icon(ico);

            settingsItem.Click({ this, &TerminalPage::_SettingsButtonOnClick });
            newTabFlyout.Items().Append(settingsItem);

            auto actionMap = _settings.ActionMap();
            const auto settingsKeyChord{ actionMap.GetKeyBindingForAction(L"Terminal.OpenSettingsUI") };
            if (settingsKeyChord)
            {
                _SetAcceleratorForMenuItem(settingsItem, settingsKeyChord);
            }

            // Create the command palette button.
            auto commandPaletteFlyout = WUX::Controls::MenuFlyoutItem{};
            commandPaletteFlyout.Text(RS_(L"CommandPaletteMenuItem"));
            const auto commandPaletteToolTip = RS_(L"CommandPaletteToolTip");

            WUX::Controls::ToolTipService::SetToolTip(commandPaletteFlyout, box_value(commandPaletteToolTip));
            Automation::AutomationProperties::SetHelpText(commandPaletteFlyout, commandPaletteToolTip);

            WUX::Controls::FontIcon commandPaletteIcon{};
            commandPaletteIcon.Glyph(L"\xE945");
            commandPaletteIcon.FontFamily(Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
            commandPaletteFlyout.Icon(commandPaletteIcon);

            commandPaletteFlyout.Click({ this, &TerminalPage::_CommandPaletteButtonOnClick });
            newTabFlyout.Items().Append(commandPaletteFlyout);

            const auto commandPaletteKeyChord{ actionMap.GetKeyBindingForAction(L"Terminal.ToggleCommandPalette") };
            if (commandPaletteKeyChord)
            {
                _SetAcceleratorForMenuItem(commandPaletteFlyout, commandPaletteKeyChord);
            }

            // Create the about button.
            auto aboutFlyout = WUX::Controls::MenuFlyoutItem{};
            aboutFlyout.Text(RS_(L"AboutMenuItem"));
            const auto aboutToolTip = RS_(L"AboutToolTip");

            WUX::Controls::ToolTipService::SetToolTip(aboutFlyout, box_value(aboutToolTip));
            Automation::AutomationProperties::SetHelpText(aboutFlyout, aboutToolTip);

            WUX::Controls::SymbolIcon aboutIcon{};
            aboutIcon.Symbol(WUX::Controls::Symbol::Help);
            aboutFlyout.Icon(aboutIcon);

            aboutFlyout.Click({ this, &TerminalPage::_AboutButtonOnClick });
            newTabFlyout.Items().Append(aboutFlyout);
        }

        // Before opening the fly-out set focus on the current tab
        // so no matter how fly-out is closed later on the focus will return to some tab.
        // We cannot do it on closing because if the window loses focus (alt+tab)
        // the closing event is not fired.
        // It is important to set the focus on the tab
        // Since the previous focus location might be discarded in the background,
        // e.g., the command palette will be dismissed by the menu,
        // and then closing the fly-out will move the focus to wrong location.
        newTabFlyout.Opening([weakThis{ get_weak() }](auto&&, auto&&) {
            if (auto page{ weakThis.get() })
            {
                page->_FocusCurrentTab(true);

                TraceLoggingWrite(
                    g_hTerminalAppProvider,
                    "NewTabMenuOpened",
                    TraceLoggingDescription("Event emitted when the new tab menu is opened"),
                    TraceLoggingValue(page->NumberOfTabs(), "TabCount", "The Count of tabs currently opened in this window"),
                    TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
                    TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));
            }
        });
        // Necessary for fly-out sub items to get focus on a tab before collapsing. Related to #15049
        newTabFlyout.Closing([weakThis{ get_weak() }](auto&&, auto&&) {
            if (auto page{ weakThis.get() })
            {
                if (!page->_commandPaletteIs(Visibility::Visible))
                {
                    page->_FocusCurrentTab(true);
                }

                TraceLoggingWrite(
                    g_hTerminalAppProvider,
                    "NewTabMenuClosed",
                    TraceLoggingDescription("Event emitted when the new tab menu is closed"),
                    TraceLoggingValue(page->NumberOfTabs(), "TabCount", "The Count of tabs currently opened in this window"),
                    TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
                    TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));
            }
        });
        _newTabButton.Flyout(newTabFlyout);

        // Attach the flyout to the vertical settings/gear button
        if (auto settingsBtn = this->VerticalSettingsButton())
        {
            settingsBtn.Flyout(newTabFlyout);
        }

        // Attach as context flyout on the vertical + button (right-click for profiles)
        if (auto newTabBtn = this->VerticalNewTabButton())
        {
            newTabBtn.ContextFlyout(newTabFlyout);
        }
    }

    // Method Description:
    // - For a given list of tab menu entries, this method will create the corresponding
    //   list of flyout items. This is a recursive method that calls itself when it comes
    //   across a folder entry.
    std::vector<WUX::Controls::MenuFlyoutItemBase> TerminalPage::_CreateNewTabFlyoutItems(IVector<NewTabMenuEntry> entries)
    {
        std::vector<WUX::Controls::MenuFlyoutItemBase> items;

        if (entries == nullptr || entries.Size() == 0)
        {
            return items;
        }

        for (const auto& entry : entries)
        {
            if (entry == nullptr)
            {
                continue;
            }

            switch (entry.Type())
            {
            case NewTabMenuEntryType::Separator:
            {
                items.push_back(WUX::Controls::MenuFlyoutSeparator{});
                break;
            }
            // A folder has a custom name and icon, and has a number of entries that require
            // us to call this method recursively.
            case NewTabMenuEntryType::Folder:
            {
                const auto folderEntry = entry.as<FolderEntry>();
                const auto folderEntries = folderEntry.Entries();

                // If the folder is empty, we should skip the entry if AllowEmpty is false, or
                // when the folder should inline.
                // The IsEmpty check includes semantics for nested (empty) folders
                if (folderEntries.Size() == 0 && (!folderEntry.AllowEmpty() || folderEntry.Inlining() == FolderEntryInlining::Auto))
                {
                    break;
                }

                // Recursively generate flyout items
                auto folderEntryItems = _CreateNewTabFlyoutItems(folderEntries);

                // If the folder should auto-inline and there is only one item, do so.
                if (folderEntry.Inlining() == FolderEntryInlining::Auto && folderEntryItems.size() == 1)
                {
                    for (auto const& folderEntryItem : folderEntryItems)
                    {
                        items.push_back(folderEntryItem);
                    }

                    break;
                }

                // Otherwise, create a flyout
                auto folderItem = WUX::Controls::MenuFlyoutSubItem{};
                folderItem.Text(folderEntry.Name());

                auto icon = _CreateNewTabFlyoutIcon(folderEntry.Icon().Resolved());
                folderItem.Icon(icon);

                for (const auto& folderEntryItem : folderEntryItems)
                {
                    folderItem.Items().Append(folderEntryItem);
                }

                // If the folder is empty, and by now we know we set AllowEmpty to true,
                // create a placeholder item here
                if (folderEntries.Size() == 0)
                {
                    auto placeholder = WUX::Controls::MenuFlyoutItem{};
                    placeholder.Text(RS_(L"NewTabMenuFolderEmpty"));
                    placeholder.IsEnabled(false);

                    folderItem.Items().Append(placeholder);
                }

                items.push_back(folderItem);
                break;
            }
            // Any "collection entry" will simply make us add each profile in the collection
            // separately. This collection is stored as a map <int, Profile>, so the correct
            // profile index is already known.
            case NewTabMenuEntryType::RemainingProfiles:
            case NewTabMenuEntryType::MatchProfiles:
            {
                const auto remainingProfilesEntry = entry.as<ProfileCollectionEntry>();
                if (remainingProfilesEntry.Profiles() == nullptr)
                {
                    break;
                }

                for (auto&& [profileIndex, remainingProfile] : remainingProfilesEntry.Profiles())
                {
                    items.push_back(_CreateNewTabFlyoutProfile(remainingProfile, profileIndex, {}));
                }

                break;
            }
            // A single profile, the profile index is also given in the entry
            case NewTabMenuEntryType::Profile:
            {
                const auto profileEntry = entry.as<ProfileEntry>();
                if (profileEntry.Profile() == nullptr)
                {
                    break;
                }

                auto profileItem = _CreateNewTabFlyoutProfile(profileEntry.Profile(), profileEntry.ProfileIndex(), profileEntry.Icon().Resolved());
                items.push_back(profileItem);
                break;
            }
            case NewTabMenuEntryType::Action:
            {
                const auto actionEntry = entry.as<ActionEntry>();
                const auto actionId = actionEntry.ActionId();
                if (_settings.ActionMap().GetActionByID(actionId))
                {
                    auto actionItem = _CreateNewTabFlyoutAction(actionId, actionEntry.Icon().Resolved());
                    items.push_back(actionItem);
                }

                break;
            }
            }
        }

        return items;
    }

    // Method Description:
    // - This method creates a flyout menu item for a given profile with the given index.
    //   It makes sure to set the correct icon, keybinding, and click-action.
    WUX::Controls::MenuFlyoutItem TerminalPage::_CreateNewTabFlyoutProfile(const Profile profile, int profileIndex, const winrt::hstring& iconPathOverride)
    {
        auto profileMenuItem = WUX::Controls::MenuFlyoutItem{};

        // Add the keyboard shortcuts based on the number of profiles defined
        // Look for a keychord that is bound to the equivalent
        // NewTab(ProfileIndex=N) action
        NewTerminalArgs newTerminalArgs{ profileIndex };
        NewTabArgs newTabArgs{ newTerminalArgs };
        const auto id = fmt::format(FMT_COMPILE(L"Terminal.OpenNewTabProfile{}"), profileIndex);
        const auto profileKeyChord{ _settings.ActionMap().GetKeyBindingForAction(id) };

        // make sure we find one to display
        if (profileKeyChord)
        {
            _SetAcceleratorForMenuItem(profileMenuItem, profileKeyChord);
        }

        auto profileName = profile.Name();
        profileMenuItem.Text(profileName);

        // If a custom icon path has been specified, set it as the icon for
        // this flyout item. Otherwise, if an icon is set for this profile, set that icon
        // for this flyout item.
        const auto& iconPath = iconPathOverride.empty() ? profile.Icon().Resolved() : iconPathOverride;
        if (!iconPath.empty())
        {
            const auto icon = _CreateNewTabFlyoutIcon(iconPath);
            profileMenuItem.Icon(icon);
        }

        if (profile.Guid() == _settings.GlobalSettings().DefaultProfile())
        {
            // Contrast the default profile with others in font weight.
            profileMenuItem.FontWeight(FontWeights::Bold());
        }

        auto newTabRun = WUX::Documents::Run();
        newTabRun.Text(RS_(L"NewTabRun/Text"));
        auto newPaneRun = WUX::Documents::Run();
        newPaneRun.Text(RS_(L"NewPaneRun/Text"));
        newPaneRun.FontStyle(FontStyle::Italic);
        auto newWindowRun = WUX::Documents::Run();
        newWindowRun.Text(RS_(L"NewWindowRun/Text"));
        newWindowRun.FontStyle(FontStyle::Italic);
        auto elevatedRun = WUX::Documents::Run();
        elevatedRun.Text(RS_(L"ElevatedRun/Text"));
        elevatedRun.FontStyle(FontStyle::Italic);

        auto textBlock = WUX::Controls::TextBlock{};
        textBlock.Inlines().Append(newTabRun);
        textBlock.Inlines().Append(WUX::Documents::LineBreak{});
        textBlock.Inlines().Append(newPaneRun);
        textBlock.Inlines().Append(WUX::Documents::LineBreak{});
        textBlock.Inlines().Append(newWindowRun);
        textBlock.Inlines().Append(WUX::Documents::LineBreak{});
        textBlock.Inlines().Append(elevatedRun);

        auto toolTip = WUX::Controls::ToolTip{};
        toolTip.Content(textBlock);
        WUX::Controls::ToolTipService::SetToolTip(profileMenuItem, toolTip);

        profileMenuItem.Click([profileIndex, weakThis{ get_weak() }](auto&&, auto&&) {
            if (auto page{ weakThis.get() })
            {
                TraceLoggingWrite(
                    g_hTerminalAppProvider,
                    "NewTabMenuItemClicked",
                    TraceLoggingDescription("Event emitted when an item from the new tab menu is invoked"),
                    TraceLoggingValue(page->NumberOfTabs(), "TabCount", "The count of tabs currently opened in this window"),
                    TraceLoggingValue("Profile", "ItemType", "The type of item that was clicked in the new tab menu"),
                    TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
                    TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));

                NewTerminalArgs newTerminalArgs{ profileIndex };
                page->_OpenNewTerminalViaDropdown(newTerminalArgs);
            }
        });

        // Using the static method on the base class seems to do what we want in terms of placement.
        WUX::Controls::Primitives::FlyoutBase::SetAttachedFlyout(profileMenuItem, _CreateRunAsAdminFlyout(profileIndex));

        // Since we are not setting the ContextFlyout property of the item we have to handle the ContextRequested event
        // and rely on the base class to show our menu.
        profileMenuItem.ContextRequested([profileMenuItem](auto&&, auto&&) {
            WUX::Controls::Primitives::FlyoutBase::ShowAttachedFlyout(profileMenuItem);
        });

        return profileMenuItem;
    }

    // Method Description:
    // - This method creates a flyout menu item for a given action
    //   It makes sure to set the correct icon, keybinding, and click-action.
    WUX::Controls::MenuFlyoutItem TerminalPage::_CreateNewTabFlyoutAction(const winrt::hstring& actionId, const winrt::hstring& iconPathOverride)
    {
        auto actionMenuItem = WUX::Controls::MenuFlyoutItem{};
        const auto action{ _settings.ActionMap().GetActionByID(actionId) };
        const auto actionKeyChord{ _settings.ActionMap().GetKeyBindingForAction(actionId) };

        if (actionKeyChord)
        {
            _SetAcceleratorForMenuItem(actionMenuItem, actionKeyChord);
        }

        actionMenuItem.Text(action.Name());

        // If a custom icon path has been specified, set it as the icon for
        // this flyout item. Otherwise, if an icon is set for this action, set that icon
        // for this flyout item.
        const auto& iconPath = iconPathOverride.empty() ? action.Icon().Resolved() : iconPathOverride;
        if (!iconPath.empty())
        {
            const auto icon = _CreateNewTabFlyoutIcon(iconPath);
            actionMenuItem.Icon(icon);
        }

        actionMenuItem.Click([action, weakThis{ get_weak() }](auto&&, auto&&) {
            if (auto page{ weakThis.get() })
            {
                TraceLoggingWrite(
                    g_hTerminalAppProvider,
                    "NewTabMenuItemClicked",
                    TraceLoggingDescription("Event emitted when an item from the new tab menu is invoked"),
                    TraceLoggingValue(page->NumberOfTabs(), "TabCount", "The count of tabs currently opened in this window"),
                    TraceLoggingValue("Action", "ItemType", "The type of item that was clicked in the new tab menu"),
                    TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
                    TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));

                page->_actionDispatch->DoAction(action.ActionAndArgs());
            }
        });

        return actionMenuItem;
    }

    // Method Description:
    // - Helper method to create an IconElement that can be passed to MenuFlyoutItems and
    //   MenuFlyoutSubItems
    IconElement TerminalPage::_CreateNewTabFlyoutIcon(const winrt::hstring& iconSource)
    {
        if (iconSource.empty())
        {
            return nullptr;
        }

        auto icon = UI::IconPathConverter::IconWUX(iconSource);
        Automation::AutomationProperties::SetAccessibilityView(icon, Automation::Peers::AccessibilityView::Raw);

        return icon;
    }

    // Function Description:
    // Called when the openNewTabDropdown keybinding is used.
    // Shows the dropdown flyout.
    void TerminalPage::_OpenNewTabDropdown()
    {
        _newTabButton.Flyout().ShowAt(_newTabButton);
    }

    void TerminalPage::_OpenNewTerminalViaDropdown(const NewTerminalArgs newTerminalArgs)
    {
        // if alt is pressed, open a pane
        const auto window = CoreWindow::GetForCurrentThread();
        const auto rAltState = window.GetKeyState(VirtualKey::RightMenu);
        const auto lAltState = window.GetKeyState(VirtualKey::LeftMenu);
        const auto altPressed = WI_IsFlagSet(lAltState, CoreVirtualKeyStates::Down) ||
                                WI_IsFlagSet(rAltState, CoreVirtualKeyStates::Down);

        const auto shiftState{ window.GetKeyState(VirtualKey::Shift) };
        const auto rShiftState = window.GetKeyState(VirtualKey::RightShift);
        const auto lShiftState = window.GetKeyState(VirtualKey::LeftShift);
        const auto shiftPressed{ WI_IsFlagSet(shiftState, CoreVirtualKeyStates::Down) ||
                                 WI_IsFlagSet(lShiftState, CoreVirtualKeyStates::Down) ||
                                 WI_IsFlagSet(rShiftState, CoreVirtualKeyStates::Down) };

        const auto ctrlState{ window.GetKeyState(VirtualKey::Control) };
        const auto rCtrlState = window.GetKeyState(VirtualKey::RightControl);
        const auto lCtrlState = window.GetKeyState(VirtualKey::LeftControl);
        const auto ctrlPressed{ WI_IsFlagSet(ctrlState, CoreVirtualKeyStates::Down) ||
                                WI_IsFlagSet(rCtrlState, CoreVirtualKeyStates::Down) ||
                                WI_IsFlagSet(lCtrlState, CoreVirtualKeyStates::Down) };

        // Check for DebugTap
        auto debugTap = this->_settings.GlobalSettings().DebugFeaturesEnabled() &&
                        WI_IsFlagSet(lAltState, CoreVirtualKeyStates::Down) &&
                        WI_IsFlagSet(rAltState, CoreVirtualKeyStates::Down);

        const auto dispatchToElevatedWindow = ctrlPressed && !IsRunningElevated();

        auto sessionType = "";
        if ((shiftPressed || dispatchToElevatedWindow) && !debugTap)
        {
            // Manually fill in the evaluated profile.
            if (newTerminalArgs.ProfileIndex() != nullptr)
            {
                // We want to promote the index to a GUID because there is no "launch to profile index" command.
                const auto profile = _settings.GetProfileForArgs(newTerminalArgs);
                if (profile)
                {
                    newTerminalArgs.Profile(::Microsoft::Console::Utils::GuidToString(profile.Guid()));
                    newTerminalArgs.StartingDirectory(_evaluatePathForCwd(profile.EvaluatedStartingDirectory()));
                }
            }

            if (dispatchToElevatedWindow)
            {
                _OpenElevatedWT(newTerminalArgs);
                sessionType = "ElevatedWindow";
            }
            else
            {
                _OpenNewWindow(newTerminalArgs);
                sessionType = "Window";
            }
        }
        else
        {
            const auto newPane = _MakePane(newTerminalArgs);
            // If the newTerminalArgs caused us to open an elevated window
            // instead of creating a pane, it may have returned nullptr. Just do
            // nothing then.
            if (!newPane)
            {
                return;
            }
            if (altPressed && !debugTap)
            {
                this->_SplitPane(_GetFocusedTabImpl(),
                                 SplitDirection::Automatic,
                                 0.5f,
                                 newPane);
                sessionType = "Pane";
            }
            else
            {
                _CreateNewTabFromPane(newPane);
                sessionType = "Tab";
            }
        }

        TraceLoggingWrite(
            g_hTerminalAppProvider,
            "NewTabMenuCreatedNewTerminalSession",
            TraceLoggingDescription("Event emitted when a new terminal was created via the new tab menu"),
            TraceLoggingValue(NumberOfTabs(), "NewTabCount", "The count of tabs currently opened in this window"),
            TraceLoggingValue(sessionType, "SessionType", "The type of session that was created"),
            TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
            TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));
    }

    std::wstring TerminalPage::_evaluatePathForCwd(const std::wstring_view path)
    {
        return Utils::EvaluateStartingDirectory(_WindowProperties.VirtualWorkingDirectory(), path);
    }

    // Method Description:
    // - Creates a new connection based on the profile settings
    // Arguments:
    // - the profile we want the settings from
    // - the terminal settings
    // Return value:
    // - the desired connection
    TerminalConnection::ITerminalConnection TerminalPage::_CreateConnectionFromSettings(Profile profile,
                                                                                        IControlSettings settings,
                                                                                        const bool inheritCursor)
    {
        static const auto textMeasurement = [&]() -> std::wstring_view {
            switch (_settings.GlobalSettings().TextMeasurement())
            {
            case TextMeasurement::Graphemes:
                return L"graphemes";
            case TextMeasurement::Wcswidth:
                return L"wcswidth";
            case TextMeasurement::Console:
                return L"console";
            default:
                return {};
            }
        }();
        static const auto ambiguousIsWide = [&]() -> bool {
            return _settings.GlobalSettings().AmbiguousWidth() == AmbiguousWidth::Wide;
        }();

        TerminalConnection::ITerminalConnection connection{ nullptr };

        auto connectionType = profile.ConnectionType();
        Windows::Foundation::Collections::ValueSet valueSet;

        if (connectionType == TerminalConnection::AzureConnection::ConnectionType() &&
            TerminalConnection::AzureConnection::IsAzureConnectionAvailable())
        {
            connection = TerminalConnection::AzureConnection{};
            valueSet = TerminalConnection::ConptyConnection::CreateSettings(winrt::hstring{},
                                                                            L".",
                                                                            L"Azure",
                                                                            false,
                                                                            L"",
                                                                            nullptr,
                                                                            settings.InitialRows(),
                                                                            settings.InitialCols(),
                                                                            winrt::guid(),
                                                                            profile.Guid());
        }

        else
        {
            auto settingsInternal{ winrt::get_self<Settings::TerminalSettings>(settings) };
            const auto environment = settingsInternal->EnvironmentVariables();

            // Update the path to be relative to whatever our CWD is.
            //
            // Refer to the examples in
            // https://en.cppreference.com/w/cpp/filesystem/path/append
            //
            // We need to do this here, to ensure we tell the ConptyConnection
            // the correct starting path. If we're being invoked from another
            // terminal instance (e.g. `wt -w 0 -d .`), then we have switched our
            // CWD to the provided path. We should treat the StartingDirectory
            // as relative to the current CWD.
            //
            // The connection must be informed of the current CWD on
            // construction, because the connection might not spawn the child
            // process until later, on another thread, after we've already
            // restored the CWD to its original value.
            auto newWorkingDirectory{ _evaluatePathForCwd(settings.StartingDirectory()) };
            connection = TerminalConnection::ConptyConnection{};
            valueSet = TerminalConnection::ConptyConnection::CreateSettings(settings.Commandline(),
                                                                            newWorkingDirectory,
                                                                            settings.StartingTitle(),
                                                                            settingsInternal->ReloadEnvironmentVariables(),
                                                                            _WindowProperties.VirtualEnvVars(),
                                                                            environment,
                                                                            settings.InitialRows(),
                                                                            settings.InitialCols(),
                                                                            winrt::guid(),
                                                                            profile.Guid());

            if (inheritCursor)
            {
                valueSet.Insert(L"inheritCursor", Windows::Foundation::PropertyValue::CreateBoolean(true));
            }
        }

        if (!textMeasurement.empty())
        {
            valueSet.Insert(L"textMeasurement", Windows::Foundation::PropertyValue::CreateString(textMeasurement));
        }
        if (ambiguousIsWide)
        {
            valueSet.Insert(L"ambiguousIsWide", Windows::Foundation::PropertyValue::CreateBoolean(true));
        }

        if (const auto id = settings.SessionId(); id != winrt::guid{})
        {
            valueSet.Insert(L"sessionId", Windows::Foundation::PropertyValue::CreateGuid(id));
        }

        connection.Initialize(valueSet);

        TraceLoggingWrite(
            g_hTerminalAppProvider,
            "ConnectionCreated",
            TraceLoggingDescription("Event emitted upon the creation of a connection"),
            TraceLoggingGuid(connectionType, "ConnectionTypeGuid", "The type of the connection"),
            TraceLoggingGuid(profile.Guid(), "ProfileGuid", "The profile's GUID"),
            TraceLoggingGuid(connection.SessionId(), "SessionGuid", "The WT_SESSION's GUID"),
            TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
            TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));

        return connection;
    }

    TerminalConnection::ITerminalConnection TerminalPage::_duplicateConnectionForRestart(const TerminalApp::TerminalPaneContent& paneContent)
    {
        if (paneContent == nullptr)
        {
            return nullptr;
        }

        const auto& control{ paneContent.GetTermControl() };
        if (control == nullptr)
        {
            return nullptr;
        }
        const auto& connection = control.Connection();
        auto profile{ paneContent.GetProfile() };

        Settings::TerminalSettingsCreateResult controlSettings{ nullptr };

        if (profile)
        {
            // TODO GH#5047 If we cache the NewTerminalArgs, we no longer need to do this.
            profile = GetClosestProfileForDuplicationOfProfile(profile);
            controlSettings = Settings::TerminalSettings::CreateWithProfile(_settings, profile);

            // Replace the Starting directory with the CWD, if given
            const auto workingDirectory = control.WorkingDirectory();
            const auto validWorkingDirectory = !workingDirectory.empty();
            if (validWorkingDirectory)
            {
                controlSettings.DefaultSettings()->StartingDirectory(workingDirectory);
            }

            // To facilitate restarting defterm connections: grab the original
            // commandline out of the connection and shove that back into the
            // settings.
            if (const auto& conpty{ connection.try_as<TerminalConnection::ConptyConnection>() })
            {
                controlSettings.DefaultSettings()->Commandline(conpty.Commandline());
            }
        }

        return _CreateConnectionFromSettings(profile, *controlSettings.DefaultSettings(), true);
    }

    // Method Description:
    // - Called when the settings button is clicked. Launches a background
    //   thread to open the settings file in the default JSON editor.
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::_SettingsButtonOnClick(const IInspectable&,
                                              const RoutedEventArgs&)
    {
        const auto window = CoreWindow::GetForCurrentThread();

        // check alt state
        const auto rAltState{ window.GetKeyState(VirtualKey::RightMenu) };
        const auto lAltState{ window.GetKeyState(VirtualKey::LeftMenu) };
        const auto altPressed{ WI_IsFlagSet(lAltState, CoreVirtualKeyStates::Down) ||
                               WI_IsFlagSet(rAltState, CoreVirtualKeyStates::Down) };

        // check shift state
        const auto shiftState{ window.GetKeyState(VirtualKey::Shift) };
        const auto lShiftState{ window.GetKeyState(VirtualKey::LeftShift) };
        const auto rShiftState{ window.GetKeyState(VirtualKey::RightShift) };
        const auto shiftPressed{ WI_IsFlagSet(shiftState, CoreVirtualKeyStates::Down) ||
                                 WI_IsFlagSet(lShiftState, CoreVirtualKeyStates::Down) ||
                                 WI_IsFlagSet(rShiftState, CoreVirtualKeyStates::Down) };

        auto target{ SettingsTarget::SettingsUI };
        if (shiftPressed)
        {
            target = SettingsTarget::SettingsFile;
        }
        else if (altPressed)
        {
            target = SettingsTarget::DefaultsFile;
        }

        const auto targetAsString = [&target]() {
            switch (target)
            {
            case SettingsTarget::SettingsFile:
                return "SettingsFile";
            case SettingsTarget::DefaultsFile:
                return "DefaultsFile";
            case SettingsTarget::SettingsUI:
            default:
                return "UI";
            }
        }();

        TraceLoggingWrite(
            g_hTerminalAppProvider,
            "NewTabMenuItemClicked",
            TraceLoggingDescription("Event emitted when an item from the new tab menu is invoked"),
            TraceLoggingValue(NumberOfTabs(), "TabCount", "The count of tabs currently opened in this window"),
            TraceLoggingValue("Settings", "ItemType", "The type of item that was clicked in the new tab menu"),
            TraceLoggingValue(targetAsString, "SettingsTarget", "The target settings file or UI"),
            TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
            TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));

        _LaunchSettings(target);
    }

    // Method Description:
    // - Called when the command palette button is clicked. Opens the command palette.
    void TerminalPage::_CommandPaletteButtonOnClick(const IInspectable&,
                                                    const RoutedEventArgs&)
    {
        auto p = LoadCommandPalette();
        p.EnableCommandPaletteMode(CommandPaletteLaunchMode::Action);
        p.Visibility(Visibility::Visible);

        TraceLoggingWrite(
            g_hTerminalAppProvider,
            "NewTabMenuItemClicked",
            TraceLoggingDescription("Event emitted when an item from the new tab menu is invoked"),
            TraceLoggingValue(NumberOfTabs(), "TabCount", "The count of tabs currently opened in this window"),
            TraceLoggingValue("CommandPalette", "ItemType", "The type of item that was clicked in the new tab menu"),
            TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
            TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));
    }

    // Method Description:
    // - Called when the about button is clicked. See _ShowAboutDialog for more info.
    // Arguments:
    // - <unused>
    // Return Value:
    // - <none>
    void TerminalPage::_AboutButtonOnClick(const IInspectable&,
                                           const RoutedEventArgs&)
    {
        _ShowAboutDialog();

        TraceLoggingWrite(
            g_hTerminalAppProvider,
            "NewTabMenuItemClicked",
            TraceLoggingDescription("Event emitted when an item from the new tab menu is invoked"),
            TraceLoggingValue(NumberOfTabs(), "TabCount", "The count of tabs currently opened in this window"),
            TraceLoggingValue("About", "ItemType", "The type of item that was clicked in the new tab menu"),
            TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
            TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));
    }

    // Method Description:
    // - Called when the users pressed keyBindings while CommandPaletteElement is open.
    // - As of GH#8480, this is also bound to the TabRowControl's KeyUp event.
    //   That should only fire when focus is in the tab row, which is hard to
    //   do. Notably, that's possible:
    //   - When you have enough tabs to make the little scroll arrows appear,
    //     click one, then hit tab
    //   - When Narrator is in Scan mode (which is the a11y bug we're fixing here)
    // - This method is effectively an extract of TermControl::_KeyHandler and TermControl::_TryHandleKeyBinding.
    // Arguments:
    // - e: the KeyRoutedEventArgs containing info about the keystroke.
    // Return Value:
    // - <none>
    void TerminalPage::_KeyDownHandler(const Windows::Foundation::IInspectable& /*sender*/, const Windows::UI::Xaml::Input::KeyRoutedEventArgs& e)
    {
        const auto keyStatus = e.KeyStatus();
        const auto vkey = gsl::narrow_cast<WORD>(e.OriginalKey());
        const auto scanCode = gsl::narrow_cast<WORD>(keyStatus.ScanCode);
        const auto modifiers = _GetPressedModifierKeys();

        // GH#11076:
        // For some weird reason we sometimes receive a WM_KEYDOWN
        // message without vkey or scanCode if a user drags a tab.
        // The KeyChord constructor has a debug assertion ensuring that all KeyChord
        // either have a valid vkey/scanCode. This is important, because this prevents
        // accidental insertion of invalid KeyChords into classes like ActionMap.
        if (!vkey && !scanCode)
        {
            return;
        }

        // Alt-Numpad# input will send us a character once the user releases
        // Alt, so we should be ignoring the individual keydowns. The character
        // will be sent through the TSFInputControl. See GH#1401 for more
        // details
        if (modifiers.IsAltPressed() && (vkey >= VK_NUMPAD0 && vkey <= VK_NUMPAD9))
        {
            return;
        }

        // GH#2235: Terminal::Settings hasn't been modified to differentiate
        // between AltGr and Ctrl+Alt yet.
        // -> Don't check for key bindings if this is an AltGr key combination.
        if (modifiers.IsAltGrPressed())
        {
            return;
        }

        const auto actionMap = _settings.ActionMap();
        if (!actionMap)
        {
            return;
        }

        const auto cmd = actionMap.GetActionByKeyChord({
            modifiers.IsCtrlPressed(),
            modifiers.IsAltPressed(),
            modifiers.IsShiftPressed(),
            modifiers.IsWinPressed(),
            vkey,
            scanCode,
        });
        if (!cmd)
        {
            return;
        }

        if (!_actionDispatch->DoAction(cmd.ActionAndArgs()))
        {
            return;
        }

        if (_commandPaletteIs(Visibility::Visible) &&
            cmd.ActionAndArgs().Action() != ShortcutAction::ToggleCommandPalette)
        {
            CommandPaletteElement().Visibility(Visibility::Collapsed);
        }
        if (_suggestionsControlIs(Visibility::Visible) &&
            cmd.ActionAndArgs().Action() != ShortcutAction::ToggleCommandPalette)
        {
            SuggestionsElement().Visibility(Visibility::Collapsed);
        }

        // Let's assume the user has bound the dead key "^" to a sendInput command that sends "b".
        // If the user presses the two keys "^a" it'll produce "bâ", despite us marking the key event as handled.
        // The following is used to manually "consume" such dead keys and clear them from the keyboard state.
        _ClearKeyboardState(vkey, scanCode);
        e.Handled(true);
    }

    bool TerminalPage::OnDirectKeyEvent(const uint32_t vkey, const uint8_t scanCode, const bool down)
    {
        const auto modifiers = _GetPressedModifierKeys();
        if (vkey == VK_SPACE && modifiers.IsAltPressed() && down)
        {
            if (const auto actionMap = _settings.ActionMap())
            {
                if (const auto cmd = actionMap.GetActionByKeyChord({
                        modifiers.IsCtrlPressed(),
                        modifiers.IsAltPressed(),
                        modifiers.IsShiftPressed(),
                        modifiers.IsWinPressed(),
                        gsl::narrow_cast<int32_t>(vkey),
                        scanCode,
                    }))
                {
                    return _actionDispatch->DoAction(cmd.ActionAndArgs());
                }
            }
        }
        return false;
    }

    // Method Description:
    // - Get the modifier keys that are currently pressed. This can be used to
    //   find out which modifiers (ctrl, alt, shift) are pressed in events that
    //   don't necessarily include that state.
    // - This is a copy of TermControl::_GetPressedModifierKeys.
    // Return Value:
    // - The Microsoft::Terminal::Core::ControlKeyStates representing the modifier key states.
    ControlKeyStates TerminalPage::_GetPressedModifierKeys() noexcept
    {
        const auto window = CoreWindow::GetForCurrentThread();
        // DONT USE
        //      != CoreVirtualKeyStates::None
        // OR
        //      == CoreVirtualKeyStates::Down
        // Sometimes with the key down, the state is Down | Locked.
        // Sometimes with the key up, the state is Locked.
        // IsFlagSet(Down) is the only correct solution.

        struct KeyModifier
        {
            VirtualKey vkey;
            ControlKeyStates flags;
        };

        constexpr std::array<KeyModifier, 7> modifiers{ {
            { VirtualKey::RightMenu, ControlKeyStates::RightAltPressed },
            { VirtualKey::LeftMenu, ControlKeyStates::LeftAltPressed },
            { VirtualKey::RightControl, ControlKeyStates::RightCtrlPressed },
            { VirtualKey::LeftControl, ControlKeyStates::LeftCtrlPressed },
            { VirtualKey::Shift, ControlKeyStates::ShiftPressed },
            { VirtualKey::RightWindows, ControlKeyStates::RightWinPressed },
            { VirtualKey::LeftWindows, ControlKeyStates::LeftWinPressed },
        } };

        ControlKeyStates flags;

        for (const auto& mod : modifiers)
        {
            const auto state = window.GetKeyState(mod.vkey);
            const auto isDown = WI_IsFlagSet(state, CoreVirtualKeyStates::Down);

            if (isDown)
            {
                flags |= mod.flags;
            }
        }

        return flags;
    }

    // Method Description:
    // - Discards currently pressed dead keys.
    // - This is a copy of TermControl::_ClearKeyboardState.
    // Arguments:
    // - vkey: The vkey of the key pressed.
    // - scanCode: The scan code of the key pressed.
    void TerminalPage::_ClearKeyboardState(const WORD vkey, const WORD scanCode) noexcept
    {
        std::array<BYTE, 256> keyState;
        if (!GetKeyboardState(keyState.data()))
        {
            return;
        }

        // As described in "Sometimes you *want* to interfere with the keyboard's state buffer":
        //   http://archives.miloush.net/michkap/archive/2006/09/10/748775.html
        // > "The key here is to keep trying to pass stuff to ToUnicode until -1 is not returned."
        std::array<wchar_t, 16> buffer;
        while (ToUnicodeEx(vkey, scanCode, keyState.data(), buffer.data(), gsl::narrow_cast<int>(buffer.size()), 0b1, nullptr) < 0)
        {
        }
    }

    // Method Description:
    // - Configure the AppKeyBindings to use our ShortcutActionDispatch and the updated ActionMap
    //    as the object to handle dispatching ShortcutAction events.
    // Arguments:
    // - bindings: An IActionMapView object to wire up with our event handlers
    void TerminalPage::_HookupKeyBindings(const IActionMapView& actionMap) noexcept
    {
        _bindings->SetDispatch(*_actionDispatch);
        _bindings->SetActionMap(actionMap);
    }

    // Method Description:
    // - Register our event handlers with our ShortcutActionDispatch. The
    //   ShortcutActionDispatch is responsible for raising the appropriate
    //   events for an ActionAndArgs. WE'll handle each possible event in our
    //   own way.
    // Arguments:
    // - <none>
    void TerminalPage::_RegisterActionCallbacks()
    {
        // Hook up the ShortcutActionDispatch object's events to our handlers.
        // They should all be hooked up here, regardless of whether or not
        // there's an actual keychord for them.
#define ON_ALL_ACTIONS(action) HOOKUP_ACTION(action);
        ALL_SHORTCUT_ACTIONS
        INTERNAL_SHORTCUT_ACTIONS
#undef ON_ALL_ACTIONS
    }

    // Method Description:
    // - Get the title of the currently focused terminal control. If this tab is
    //   the focused tab, then also bubble this title to any listeners of our
    //   TitleChanged event.
    // Arguments:
    // - tab: the Tab to update the title for.
    void TerminalPage::_UpdateTitle(const Tab& tab)
    {
        if (tab == _GetFocusedTab())
        {
            TitleChanged.raise(*this, nullptr);
        }
    }

    // Method Description:
    // - Connects event handlers to the TermControl for events that we want to
    //   handle. This includes:
    //    * the Copy and Paste events, for setting and retrieving clipboard data
    //      on the right thread
    // Arguments:
    // - term: The newly created TermControl to connect the events for
    void TerminalPage::_RegisterTerminalEvents(TermControl term)
    {
        term.RaiseNotice({ this, &TerminalPage::_ControlNoticeRaisedHandler });

        term.WriteToClipboard({ get_weak(), &TerminalPage::_copyToClipboard });
        term.PasteFromClipboard({ this, &TerminalPage::_PasteFromClipboardHandler });

        term.OpenHyperlink({ this, &TerminalPage::_OpenHyperlinkHandler });

        // Add an event handler for when the terminal or tab wants to set a
        // progress indicator on the taskbar
        term.SetTaskbarProgress({ get_weak(), &TerminalPage::_SetTaskbarProgressHandler });

        term.ConnectionStateChanged({ get_weak(), &TerminalPage::_ConnectionStateChangedHandler });

        term.PropertyChanged([weakThis = get_weak()](auto& /*sender*/, auto& e) {
            if (auto page{ weakThis.get() })
            {
                if (e.PropertyName() == L"BackgroundBrush")
                {
                    page->_updateThemeColors();
                }
            }
        });

        term.ShowWindowChanged({ get_weak(), &TerminalPage::_ShowWindowChangedHandler });
        term.SearchMissingCommand({ get_weak(), &TerminalPage::_SearchMissingCommandHandler });
        term.WindowSizeChanged({ get_weak(), &TerminalPage::_WindowSizeChanged });

        // Don't even register for the event if the feature is compiled off.
        if constexpr (Feature_ShellCompletions::IsEnabled())
        {
            term.CompletionsChanged({ get_weak(), &TerminalPage::_ControlCompletionsChangedHandler });
        }
        winrt::weak_ref<TermControl> weakTerm{ term };
        term.ContextMenu().Opening([weak = get_weak(), weakTerm](auto&& sender, auto&& /*args*/) {
            if (const auto& page{ weak.get() })
            {
                page->_PopulateContextMenu(weakTerm.get(), sender.try_as<MUX::Controls::CommandBarFlyout>(), false);
            }
        });
        term.SelectionContextMenu().Opening([weak = get_weak(), weakTerm](auto&& sender, auto&& /*args*/) {
            if (const auto& page{ weak.get() })
            {
                page->_PopulateContextMenu(weakTerm.get(), sender.try_as<MUX::Controls::CommandBarFlyout>(), true);
            }
        });
        if constexpr (Feature_QuickFix::IsEnabled())
        {
            term.QuickFixMenu().Opening([weak = get_weak(), weakTerm](auto&& sender, auto&& /*args*/) {
                if (const auto& page{ weak.get() })
                {
                    page->_PopulateQuickFixMenu(weakTerm.get(), sender.try_as<Controls::MenuFlyout>());
                }
            });
        }
    }

    // Method Description:
    // - Connects event handlers to the Tab for events that we want to
    //   handle. This includes:
    //    * the TitleChanged event, for changing the text of the tab
    //    * the Color{Selected,Cleared} events to change the color of a tab.
    // Arguments:
    // - hostingTab: The Tab that's hosting this TermControl instance
    void TerminalPage::_RegisterTabEvents(Tab& hostingTab)
    {
        auto weakTab{ hostingTab.get_weak() };
        auto weakThis{ get_weak() };
        // PropertyChanged is the generic mechanism by which the Tab
        // communicates changes to any of its observable properties, including
        // the Title
        hostingTab.PropertyChanged([weakTab, weakThis](auto&&, const WUX::Data::PropertyChangedEventArgs& args) {
            auto page{ weakThis.get() };
            auto tab{ weakTab.get() };
            if (page && tab)
            {
                const auto propertyName = args.PropertyName();
                if (propertyName == L"Title")
                {
                    page->_UpdateTitle(*tab);
                }
                else if (propertyName == L"Content")
                {
                    if (*tab == page->_GetFocusedTab())
                    {
                        const auto children = page->_tabContent.Children();

                        children.Clear();
                        if (auto content = tab->Content())
                        {
                            page->_tabContent.Children().Append(std::move(content));
                        }

                        tab->Focus(FocusState::Programmatic);
                    }
                }
            }
        });

        // Add an event handler for when the terminal or tab wants to set a
        // progress indicator on the taskbar
        hostingTab.TaskbarProgressChanged({ get_weak(), &TerminalPage::_SetTaskbarProgressHandler });

        hostingTab.RestartTerminalRequested({ get_weak(), &TerminalPage::_restartPaneConnection });
    }

    // Method Description:
    // - Helper to manually exit "zoom" when certain actions take place.
    //   Anything that modifies the state of the pane tree should probably
    //   un-zoom the focused pane first, so that the user can see the full pane
    //   tree again. These actions include:
    //   * Splitting a new pane
    //   * Closing a pane
    //   * Moving focus between panes
    //   * Resizing a pane
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::_UnZoomIfNeeded()
    {
        if (const auto activeTab{ _GetFocusedTabImpl() })
        {
            if (activeTab->IsZoomed())
            {
                // Remove the content from the tab first, so Pane::UnZoom can
                // re-attach the content to the tree w/in the pane
                _tabContent.Children().Clear();
                // In ExitZoom, we'll change the Tab's Content(), triggering the
                // content changed event, which will re-attach the tab's new content
                // root to the tree.
                activeTab->ExitZoom();
            }
        }
    }

    // Method Description:
    // - Attempt to move focus between panes, as to focus the child on
    //   the other side of the separator. See Pane::NavigateFocus for details.
    // - Moves the focus of the currently focused tab.
    // Arguments:
    // - direction: The direction to move the focus in.
    // Return Value:
    // - Whether changing the focus succeeded. This allows a keychord to propagate
    //   to the terminal when no other panes are present (GH#6219)
    bool TerminalPage::_MoveFocus(const FocusDirection& direction)
    {
        if (const auto tabImpl{ _GetFocusedTabImpl() })
        {
            return tabImpl->NavigateFocus(direction);
        }
        return false;
    }

    // Method Description:
    // - Attempt to swap the positions of the focused pane with another pane.
    //   See Pane::SwapPane for details.
    // Arguments:
    // - direction: The direction to move the focused pane in.
    // Return Value:
    // - true if panes were swapped.
    bool TerminalPage::_SwapPane(const FocusDirection& direction)
    {
        if (const auto tabImpl{ _GetFocusedTabImpl() })
        {
            _UnZoomIfNeeded();
            return tabImpl->SwapPane(direction);
        }
        return false;
    }

    TermControl TerminalPage::_GetActiveControl() const
    {
        if (const auto tabImpl{ _GetFocusedTabImpl() })
        {
            return tabImpl->GetActiveTerminalControl();
        }
        return nullptr;
    }

    CommandPalette TerminalPage::LoadCommandPalette()
    {
        if (const auto p = CommandPaletteElement())
        {
            return p;
        }

        return _loadCommandPaletteSlowPath();
    }
    bool TerminalPage::_commandPaletteIs(WUX::Visibility visibility)
    {
        const auto p = CommandPaletteElement();
        return p && p.Visibility() == visibility;
    }

    CommandPalette TerminalPage::_loadCommandPaletteSlowPath()
    {
        const auto p = FindName(L"CommandPaletteElement").as<CommandPalette>();

        p.SetActionMap(_settings.ActionMap());

        // When the visibility of the command palette changes to "collapsed",
        // the palette has been closed. Toss focus back to the currently active control.
        p.RegisterPropertyChangedCallback(UIElement::VisibilityProperty(), [this](auto&&, auto&&) {
            if (_commandPaletteIs(Visibility::Collapsed))
            {
                _FocusActiveControl(nullptr, nullptr);
            }
        });
        p.DispatchCommandRequested({ this, &TerminalPage::_OnDispatchCommandRequested });
        p.CommandLineExecutionRequested({ this, &TerminalPage::_OnCommandLineExecutionRequested });
        p.SwitchToTabRequested({ this, &TerminalPage::_OnSwitchToTabRequested });
        p.PreviewAction({ this, &TerminalPage::_PreviewActionHandler });

        return p;
    }

    SuggestionsControl TerminalPage::LoadSuggestionsUI()
    {
        if (const auto p = SuggestionsElement())
        {
            return p;
        }

        return _loadSuggestionsElementSlowPath();
    }
    bool TerminalPage::_suggestionsControlIs(WUX::Visibility visibility)
    {
        const auto p = SuggestionsElement();
        return p && p.Visibility() == visibility;
    }

    SuggestionsControl TerminalPage::_loadSuggestionsElementSlowPath()
    {
        const auto p = FindName(L"SuggestionsElement").as<SuggestionsControl>();

        p.RegisterPropertyChangedCallback(UIElement::VisibilityProperty(), [this](auto&&, auto&&) {
            if (SuggestionsElement().Visibility() == Visibility::Collapsed)
            {
                _FocusActiveControl(nullptr, nullptr);
            }
        });
        p.DispatchCommandRequested({ this, &TerminalPage::_OnDispatchCommandRequested });
        p.PreviewAction({ this, &TerminalPage::_PreviewActionHandler });

        return p;
    }

    // Method Description:
    // - Warn the user that they are about to close all open windows, then
    //   signal that we want to close everything.
    safe_void_coroutine TerminalPage::RequestQuit()
    {
        if (!_displayingCloseDialog)
        {
            _displayingCloseDialog = true;

            const auto weak = get_weak();
            auto warningResult = co_await _ShowQuitDialog();
            const auto strong = weak.get();
            if (!strong)
            {
                co_return;
            }

            _displayingCloseDialog = false;

            if (warningResult != ContentDialogResult::Primary)
            {
                co_return;
            }

            QuitRequested.raise(nullptr, nullptr);
        }
    }

    void TerminalPage::PersistState()
    {
        // This method may be called for a window even if it hasn't had a tab yet or lost all of them.
        // We shouldn't persist such windows.
        const auto tabCount = _tabs.Size();
        if (_startupState != StartupState::Initialized || tabCount == 0)
        {
            return;
        }

        std::vector<ActionAndArgs> actions;

        auto normalizeAgentShortForPersist = [](std::wstring_view raw) -> std::wstring {
            const auto lower = AgentSessionEnumerator::detail::ToLowerW(raw);
            if (lower == L"grok" || lower.find(L"grok") != std::wstring::npos) return L"grok";
            if (lower == L"agy" || lower.find(L"antigravity") != std::wstring::npos) return L"agy";
            if (lower == L"opencode" || lower.find(L"opencode") != std::wstring::npos) return L"opencode";
            if (lower == L"codex" || lower.find(L"codex") != std::wstring::npos) return L"codex";
            if (lower == L"copilot" || lower.find(L"copilot") != std::wstring::npos) return L"copilot";
            if (lower == L"claude" || lower.find(L"claude") != std::wstring::npos) return L"claude";
            return {};
        };

        auto getTabProcessStartEpoch = [](const implementation::Tab& tabImpl) -> int64_t {
            if (const auto pane = tabImpl.GetActivePane())
            {
                if (const auto control = pane->GetTerminalControl())
                {
                    if (const auto conn = control.Connection())
                    {
                        if (const auto pty = conn.try_as<winrt::Microsoft::Terminal::TerminalConnection::ConptyConnection>())
                        {
                            const uint64_t procHandle = pty.RootProcessHandle();
                            if (procHandle != 0)
                            {
                                FILETIME ftCreate{}, ftExit{}, ftKernel{}, ftUser{};
                                if (GetProcessTimes(reinterpret_cast<HANDLE>(procHandle), &ftCreate, &ftExit, &ftKernel, &ftUser))
                                {
                                    ULARGE_INTEGER ui{};
                                    ui.LowPart = ftCreate.dwLowDateTime;
                                    ui.HighPart = ftCreate.dwHighDateTime;
                                    constexpr uint64_t kWindowsToUnixEpoch100ns = 116444736000000000ULL;
                                    if (ui.QuadPart > kWindowsToUnixEpoch100ns)
                                    {
                                        return static_cast<int64_t>((ui.QuadPart - kWindowsToUnixEpoch100ns) / 10000000ULL);
                                    }
                                }
                            }
                        }
                    }
                }
            }
            return 0;
        };

        auto isGenericAgentTitle = [](std::wstring_view t) -> bool {
            const auto low = AgentSessionEnumerator::detail::ToLowerW(AgentSessionEnumerator::detail::TrimW(t));
            return low.empty() ||
                   low == L"grok" || low == L"antigravity" || low == L"agy" ||
                   low == L"opencode" || low == L"codex" || low == L"copilot" ||
                   low == L"copilot cli" || low == L"windows powershell" ||
                   low == L"command prompt" || low == L"powershell" || low == L"pwsh";
        };

        struct PersistTabEntry
        {
            implementation::Tab* tab{ nullptr };
            std::vector<ActionAndArgs> tabActions;
            NewTerminalArgs newTermArgs{ nullptr };
            std::wstring agentShort;
            std::wstring existingCmd;
            std::wstring explicitSessionId;
            bool yolo{ false };
        };

        std::vector<PersistTabEntry> entries;
        entries.reserve(_tabs.Size());
        std::unordered_set<std::wstring> claimedSessionIds;
        bool needEnumerateSessions = false;

        for (auto tab : _tabs)
        {
            auto t = winrt::get_self<implementation::Tab>(tab);
            PersistTabEntry entry{};
            entry.tab = t;
            entry.tabActions = t->BuildStartupActions(BuildStartupKind::Persist);

            if (!entry.tabActions.empty() && entry.tabActions.front().Action() == ShortcutAction::NewTab)
            {
                if (const auto ntArgs = entry.tabActions.front().Args().try_as<NewTabArgs>())
                {
                    if (const auto termArgs = ntArgs.ContentArgs().try_as<NewTerminalArgs>())
                    {
                        entry.newTermArgs = termArgs;
                        entry.existingCmd = std::wstring{ termArgs.Commandline() };
                        entry.agentShort = t->GetBoundAgentShort();
                        if (entry.agentShort.empty())
                        {
                            entry.agentShort = normalizeAgentShortForPersist(t->GetEffectiveAgentCommand());
                        }
                        if (entry.agentShort.empty())
                        {
                            entry.agentShort = normalizeAgentShortForPersist(entry.existingCmd);
                        }

                        if (!entry.agentShort.empty())
                        {
                            entry.yolo = !t->GetBoundSessionId().empty()
                                             ? t->GetBoundSessionYolo()
                                             : AgentSessionEnumerator::DetectYoloFlag(entry.existingCmd);

                            if (!t->GetBoundSessionId().empty())
                            {
                                const auto idLow = AgentSessionEnumerator::detail::ToLowerW(t->GetBoundSessionId());
                                if (claimedSessionIds.find(idLow) == claimedSessionIds.end())
                                {
                                    entry.explicitSessionId = t->GetBoundSessionId();
                                    claimedSessionIds.insert(idLow);
                                    needEnumerateSessions = true;
                                }
                                else
                                {
                                    // Duplicate bound ID across tabs — clear and re-match distinctly
                                    needEnumerateSessions = true;
                                }
                            }
                            else
                            {
                                const auto extracted = AgentSessionEnumerator::ExtractSessionIdFromCommandline(entry.agentShort, entry.existingCmd);
                                const auto idLow = AgentSessionEnumerator::detail::ToLowerW(extracted);
                                if (!extracted.empty() && claimedSessionIds.find(idLow) == claimedSessionIds.end())
                                {
                                    entry.explicitSessionId = extracted;
                                    claimedSessionIds.insert(idLow);
                                    needEnumerateSessions = true;
                                }
                                else
                                {
                                    needEnumerateSessions = true;
                                }
                            }
                        }
                    }
                }
            }

            entries.push_back(std::move(entry));
        }

        std::vector<AgentSessionEnumerator::AgentSessionInfo> allSessions;
        if (needEnumerateSessions)
        {
            allSessions = AgentSessionEnumerator::EnumerateAll();
        }

        auto dirExists = [](std::wstring_view raw) -> std::wstring {
            const std::wstring cleaned = AgentSessionEnumerator::detail::CleanPath(raw);
            if (cleaned.empty())
            {
                return {};
            }
            std::error_code ec;
            return std::filesystem::exists(cleaned, ec) ? cleaned : std::wstring{};
        };

        auto resolveBestWorkingDir = [&](const PersistTabEntry& entry, std::wstring_view sessionDbDir) -> std::wstring {
            if (entry.tab)
            {
                if (auto ov = dirExists(entry.tab->GetWorkingFolderOverride()); !ov.empty())
                {
                    return ov;
                }
                if (const auto ctrl = entry.tab->GetActiveTerminalControl())
                {
                    if (auto live = dirExists(ctrl.WorkingDirectory()); !live.empty())
                    {
                        return live;
                    }
                }
            }
            if (auto sdb = dirExists(sessionDbDir); !sdb.empty())
            {
                if (AgentSessionEnumerator::ReadGitCheckoutInfo(sdb).isWorktree)
                {
                    return sdb;
                }
            }
            if (entry.tab)
            {
                if (auto liveWt = dirExists(entry.tab->GetLiveWorkingFolder()); !liveWt.empty())
                {
                    if (AgentSessionEnumerator::ReadGitCheckoutInfo(liveWt).isWorktree)
                    {
                        return liveWt;
                    }
                }
                const std::wstring issue{ entry.tab->GetWorkingIssue() };
                if (!issue.empty())
                {
                    std::wstring base = dirExists(sessionDbDir);
                    if (base.empty()) base = dirExists(entry.tab->GetLiveWorkingFolder());
                    if (base.empty()) base = dirExists(entry.tab->GetEffectiveWorkingFolder());
                    if (base.empty()) base = dirExists(AgentSessionEnumerator::ExtractBatCdDirectory(entry.existingCmd));
                    if (!base.empty())
                    {
                        if (auto wt = dirExists(AgentSessionEnumerator::FindWorktreeForIssue(base, issue)); !wt.empty())
                        {
                            return wt;
                        }
                    }
                }
            }
            if (auto sdb = dirExists(sessionDbDir); !sdb.empty()) return sdb;
            if (auto bat = dirExists(AgentSessionEnumerator::ExtractBatCdDirectory(entry.existingCmd)); !bat.empty()) return bat;
            if (entry.tab)
            {
                if (auto eff = dirExists(entry.tab->GetEffectiveWorkingFolder()); !eff.empty()) return eff;
            }
            return dirExists(entry.newTermArgs ? std::wstring_view{ entry.newTermArgs.StartingDirectory() } : std::wstring_view{});
        };

        for (auto& entry : entries)
        {
            if (entry.tab)
            {
                if (!entry.tab->IsManagedAgent())
                {
                    // Managed console-launched model: leave unmanaged/ad-hoc tabs untouched
                    continue;
                }
                entry.agentShort = entry.tab->GetBoundAgentShort();
                if (entry.agentShort.empty())
                {
                    entry.agentShort = normalizeAgentShortForPersist(entry.tab->GetEffectiveAgentCommand());
                }
                if (entry.agentShort.empty())
                {
                    entry.agentShort = normalizeAgentShortForPersist(entry.existingCmd);
                }
            }
            if (entry.newTermArgs && !entry.agentShort.empty())
            {
                const auto tabIssue = entry.tab ? AgentSessionEnumerator::detail::ToLowerW(entry.tab->GetWorkingIssue()) : std::wstring{};
                const auto tabCustomTitle = entry.tab ? std::wstring{ entry.tab->GetTabText() } : std::wstring{};
                const auto tabTitle = entry.tab ? std::wstring{ entry.tab->Title() } : std::wstring{};

                auto titleMatchesSession = [&](std::wstring_view rawTabTitle, std::wstring_view sessionTitleLow) -> bool {
                    if (isGenericAgentTitle(rawTabTitle) || sessionTitleLow.empty())
                    {
                        return false;
                    }
                    const auto norm = AgentSessionEnumerator::detail::ToLowerW(
                        AgentSessionEnumerator::NormalizeLiveAgentTitle(rawTabTitle));
                    return norm.size() >= 4 &&
                           (sessionTitleLow.find(norm) != std::wstring::npos ||
                            norm.find(sessionTitleLow) != std::wstring::npos);
                };

                // If the user switched sessions inside OpenCode/Grok/etc., re-bind when live title/issue clearly matches another unclaimed session
                if (!entry.explicitSessionId.empty() && !allSessions.empty())
                {
                    const auto curLow = AgentSessionEnumerator::detail::ToLowerW(entry.explicitSessionId);
                    bool curMatches = false;
                    for (const auto& s : allSessions)
                    {
                        if (AgentSessionEnumerator::detail::ToLowerW(s.id) == curLow)
                        {
                            const auto sTitleLow = AgentSessionEnumerator::detail::ToLowerW(s.title);
                            const auto sIssueLow = AgentSessionEnumerator::detail::ToLowerW(s.issueHint);
                            if ((!tabIssue.empty() && (sIssueLow == tabIssue || sTitleLow.find(tabIssue) != std::wstring::npos)) ||
                                titleMatchesSession(tabCustomTitle, sTitleLow) ||
                                titleMatchesSession(tabTitle, sTitleLow))
                            {
                                curMatches = true;
                            }
                            break;
                        }
                    }
                    if (!curMatches)
                    {
                        for (const auto& s : allSessions)
                        {
                            if (AgentSessionEnumerator::detail::ToLowerW(s.agentShort) != entry.agentShort) continue;
                            const auto candLow = AgentSessionEnumerator::detail::ToLowerW(s.id);
                            if (candLow == curLow || claimedSessionIds.find(candLow) != claimedSessionIds.end()) continue;
                            const auto sTitleLow = AgentSessionEnumerator::detail::ToLowerW(s.title);
                            const auto sIssueLow = AgentSessionEnumerator::detail::ToLowerW(s.issueHint);
                            if ((!tabIssue.empty() && (sIssueLow == tabIssue || sTitleLow.find(tabIssue) != std::wstring::npos)) ||
                                titleMatchesSession(tabCustomTitle, sTitleLow) ||
                                titleMatchesSession(tabTitle, sTitleLow))
                            {
                                claimedSessionIds.erase(curLow);
                                claimedSessionIds.insert(candLow);
                                entry.explicitSessionId = s.id;
                                if (entry.tab)
                                {
                                    entry.tab->SetBoundAgentSession(entry.agentShort, s.id, entry.yolo);
                                }
                                break;
                            }
                        }
                    }
                }

                if (!entry.explicitSessionId.empty())
                {
                    std::wstring sessDir;
                    const auto curLow = AgentSessionEnumerator::detail::ToLowerW(entry.explicitSessionId);
                    for (const auto& s : allSessions)
                    {
                        if (AgentSessionEnumerator::detail::ToLowerW(s.id) == curLow)
                        {
                            sessDir = AgentSessionEnumerator::detail::CleanPath(s.workingDir);
                            break;
                        }
                    }
                    const std::wstring finalDir = resolveBestWorkingDir(entry, sessDir);
                    if (const auto resumeCmd = AgentSessionEnumerator::BuildResumeCommand(entry.agentShort, entry.explicitSessionId, entry.yolo, finalDir);
                        !resumeCmd.empty())
                    {
                        entry.newTermArgs.Commandline(winrt::hstring{ resumeCmd });
                    }
                    if (!finalDir.empty())
                    {
                        entry.newTermArgs.StartingDirectory(winrt::hstring{ finalDir });
                    }
                }
                else
                {
                    std::wstring effFolder = AgentSessionEnumerator::detail::CleanPath(entry.newTermArgs.StartingDirectory());
                    if (effFolder.empty() && entry.tab)
                    {
                        effFolder = AgentSessionEnumerator::detail::CleanPath(entry.tab->GetEffectiveWorkingFolder());
                    }
                    if (effFolder.empty())
                    {
                        effFolder = AgentSessionEnumerator::ExtractBatCdDirectory(entry.existingCmd);
                    }
                    else if (const auto batDir = AgentSessionEnumerator::ExtractBatCdDirectory(entry.existingCmd); !batDir.empty())
                    {
                        effFolder = batDir;
                    }

                    const auto effFolderLower = AgentSessionEnumerator::detail::ToLowerW(effFolder);
                    const auto effLeafLower = AgentSessionEnumerator::detail::ToLowerW(AgentSessionEnumerator::detail::ShortFolderName(effFolder));
                    const int64_t procStartEpoch = entry.tab ? getTabProcessStartEpoch(*entry.tab) : 0;

                    int bestScore = -1;
                    size_t bestIdx = allSessions.size();

                    for (size_t i = 0; i < allSessions.size(); ++i)
                    {
                        const auto& s = allSessions[i];
                        if (AgentSessionEnumerator::detail::ToLowerW(s.agentShort) != entry.agentShort)
                        {
                            continue;
                        }
                        const auto idLower = AgentSessionEnumerator::detail::ToLowerW(s.id);
                        if (claimedSessionIds.find(idLower) != claimedSessionIds.end())
                        {
                            continue;
                        }

                        int score = 0;
                        const auto sTitleLower = AgentSessionEnumerator::detail::ToLowerW(s.title);
                        const auto sIssueLower = AgentSessionEnumerator::detail::ToLowerW(s.issueHint);
                        const auto sDirLower = AgentSessionEnumerator::detail::ToLowerW(AgentSessionEnumerator::detail::CleanPath(s.workingDir));
                        const auto sSrcWsLower = AgentSessionEnumerator::detail::ToLowerW(AgentSessionEnumerator::detail::CleanPath(s.sourceWorkspaceDir));
                        const auto sLeafLower = AgentSessionEnumerator::detail::ToLowerW(AgentSessionEnumerator::detail::ShortFolderName(s.workingDir));

                        if (!tabIssue.empty() &&
                            ((!sIssueLower.empty() && sIssueLower == tabIssue) ||
                             sTitleLower.find(tabIssue) != std::wstring::npos))
                        {
                            score += 1000;
                        }

                        if (titleMatchesSession(tabCustomTitle, sTitleLower))
                        {
                            score += 600;
                        }
                        if (tabTitle != tabCustomTitle && titleMatchesSession(tabTitle, sTitleLower))
                        {
                            score += 600;
                        }

                        if (!effFolderLower.empty())
                        {
                            if (!sDirLower.empty() && sDirLower == effFolderLower)
                            {
                                score += 400;
                            }
                            else if (!sSrcWsLower.empty() && sSrcWsLower == effFolderLower)
                            {
                                score += 300;
                            }
                            else if (!effLeafLower.empty() && effLeafLower.size() >= 4 && sDirLower.find(effLeafLower) != std::wstring::npos)
                            {
                                score += 250;
                            }
                            else if (!effLeafLower.empty() && sLeafLower == effLeafLower)
                            {
                                score += 200;
                            }
                        }

                        if (procStartEpoch > 0 && s.sortEpochSeconds >= procStartEpoch - 15)
                        {
                            score += 300;
                        }

                        if (score > bestScore ||
                            (score == bestScore && bestIdx < allSessions.size() && s.sortEpochSeconds > allSessions[bestIdx].sortEpochSeconds))
                        {
                            bestScore = score;
                            bestIdx = i;
                        }
                    }

                    if (bestIdx < allSessions.size() && bestScore >= 200)
                    {
                        const auto& best = allSessions[bestIdx];
                        claimedSessionIds.insert(AgentSessionEnumerator::detail::ToLowerW(best.id));
                        if (entry.tab)
                        {
                            entry.tab->SetBoundAgentSession(entry.agentShort, best.id, entry.yolo);
                        }
                        const std::wstring finalDir = resolveBestWorkingDir(entry, best.workingDir);
                        if (const auto resumeCmd = AgentSessionEnumerator::BuildResumeCommand(entry.agentShort, best.id, entry.yolo, finalDir);
                            !resumeCmd.empty())
                        {
                            entry.newTermArgs.Commandline(winrt::hstring{ resumeCmd });
                        }
                        if (!finalDir.empty())
                        {
                            entry.newTermArgs.StartingDirectory(winrt::hstring{ finalDir });
                        }
                    }
                    else if (entry.agentShort == L"grok")
                    {
                        // Guarantee Grok tabs never fall back to raw l_grok.bat (which starts a blank session)
                        const std::wstring finalDir = resolveBestWorkingDir(entry, effFolder);
                        std::wstring cmd = entry.yolo ? L"grok --always-approve" : L"grok";
                        if (!finalDir.empty())
                        {
                            cmd += L" --cwd \"" + finalDir + L"\"";
                            entry.newTermArgs.StartingDirectory(winrt::hstring{ finalDir });
                        }
                        cmd += L" --continue";
                        entry.newTermArgs.Commandline(winrt::hstring{ cmd });
                    }
                }
            }

            actions.insert(actions.end(),
                           std::make_move_iterator(entry.tabActions.begin()),
                           std::make_move_iterator(entry.tabActions.end()));
        }

        // Save managed-agent manifest alongside state.json
        _SaveManagedAgentsManifest();

        // Avoid persisting a window with zero tabs, because `BuildStartupActions` happened to return an empty vector.
        if (actions.empty())
        {
            return;
        }

        // if the focused tab was not the last tab, restore that
        auto idx = _GetFocusedTabIndex();
        if (idx && idx != tabCount - 1)
        {
            ActionAndArgs action;
            action.Action(ShortcutAction::SwitchToTab);
            SwitchToTabArgs switchToTabArgs{ idx.value() };
            action.Args(switchToTabArgs);

            actions.emplace_back(std::move(action));
        }

        // If the user set a custom name, save it
        if (const auto& windowName{ _WindowProperties.WindowName() }; !windowName.empty())
        {
            ActionAndArgs action;
            action.Action(ShortcutAction::RenameWindow);
            RenameWindowArgs args{ windowName };
            action.Args(args);

            actions.emplace_back(std::move(action));
        }

        WindowLayout layout;
        layout.TabLayout(winrt::single_threaded_vector<ActionAndArgs>(std::move(actions)));

        auto mode = LaunchMode::DefaultMode;
        WI_SetFlagIf(mode, LaunchMode::FullscreenMode, _isFullscreen);
        WI_SetFlagIf(mode, LaunchMode::FocusMode, _isInFocusMode);
        WI_SetFlagIf(mode, LaunchMode::MaximizedMode, _isMaximized);

        layout.LaunchMode({ mode });

        // Only save the content size because the tab size will be added on load.
        const auto contentWidth = static_cast<float>(_tabContent.ActualWidth());
        const auto contentHeight = static_cast<float>(_tabContent.ActualHeight());
        const winrt::Windows::Foundation::Size windowSize{ contentWidth, contentHeight };

        layout.InitialSize(windowSize);

        // We don't actually know our own position. So we have to ask the window
        // layer for that.
        const auto launchPosRequest{ winrt::make<LaunchPositionRequest>() };
        RequestLaunchPosition.raise(*this, launchPosRequest);
        layout.InitialPosition(launchPosRequest.Position());

        ApplicationState::SharedInstance().AppendPersistedWindowLayout(layout);
    }

    // Method Description:
    // - Close the terminal app. If there is more
    //   than one tab opened, show a warning dialog.
    safe_void_coroutine TerminalPage::CloseWindow()
    {
        if (_HasMultipleTabs() &&
            _settings.GlobalSettings().ConfirmCloseAllTabs() &&
            !_displayingCloseDialog)
        {
            if (_newTabButton && _newTabButton.Flyout())
            {
                _newTabButton.Flyout().Hide();
            }
            _DismissTabContextMenus();
            _displayingCloseDialog = true;
            auto warningResult = co_await _ShowCloseWarningDialog();
            _displayingCloseDialog = false;

            if (warningResult != ContentDialogResult::Primary)
            {
                co_return;
            }
        }

        CloseWindowRequested.raise(*this, nullptr);
    }

    std::vector<IPaneContent> TerminalPage::Panes() const
    {
        std::vector<IPaneContent> panes;

        for (const auto tab : _tabs)
        {
            const auto impl = _GetTabImpl(tab);
            if (!impl)
            {
                continue;
            }

            impl->GetRootPane()->WalkTree([&](auto&& pane) {
                if (auto content = pane->GetContent())
                {
                    panes.push_back(std::move(content));
                }
            });
        }

        return panes;
    }

    // Method Description:
    // - Move the viewport of the terminal of the currently focused tab up or
    //      down a number of lines.
    // Arguments:
    // - scrollDirection: ScrollUp will move the viewport up, ScrollDown will move the viewport down
    // - rowsToScroll: a number of lines to move the viewport. If not provided we will use a system default.
    void TerminalPage::_Scroll(ScrollDirection scrollDirection, const Windows::Foundation::IReference<uint32_t>& rowsToScroll)
    {
        if (const auto tabImpl{ _GetFocusedTabImpl() })
        {
            uint32_t realRowsToScroll;
            if (rowsToScroll == nullptr)
            {
                // The magic value of WHEEL_PAGESCROLL indicates that we need to scroll the entire page
                realRowsToScroll = _systemRowsToScroll == WHEEL_PAGESCROLL ?
                                       tabImpl->GetActiveTerminalControl().ViewHeight() :
                                       _systemRowsToScroll;
            }
            else
            {
                // use the custom value specified in the command
                realRowsToScroll = rowsToScroll.Value();
            }
            auto scrollDelta = _ComputeScrollDelta(scrollDirection, realRowsToScroll);
            tabImpl->Scroll(scrollDelta);
        }
    }

    // Method Description:
    // - Moves the currently active pane on the currently active tab to the
    //   specified tab. If the tab index is greater than the number of
    //   tabs, then a new tab will be created for the pane. Similarly, if a pane
    //   is the last remaining pane on a tab, that tab will be closed upon moving.
    // - No move will occur if the tabIdx is the same as the current tab, or if
    //   the specified tab is not a host of terminals (such as the settings tab).
    // - If the Window is specified, the pane will instead be detached and moved
    //   to the window with the given name/id.
    // Return Value:
    // - true if the pane was successfully moved to the new tab.
    bool TerminalPage::_MovePane(MovePaneArgs args)
    {
        const auto tabIdx{ args.TabIndex() };
        const auto windowId{ args.Window() };

        auto focusedTab{ _GetFocusedTabImpl() };

        if (!focusedTab)
        {
            return false;
        }

        // If there was a windowId in the action, try to move it to the
        // specified window instead of moving it in our tab row.
        if (!windowId.empty())
        {
            if (const auto tabImpl{ _GetFocusedTabImpl() })
            {
                if (const auto pane{ tabImpl->GetActivePane() })
                {
                    auto startupActions = pane->BuildStartupActions(0, 1, BuildStartupKind::MovePane);
                    _DetachPaneFromWindow(pane);
                    _MoveContent(std::move(startupActions.args), windowId, tabIdx);
                    focusedTab->DetachPane();

                    if (auto autoPeer = Automation::Peers::FrameworkElementAutomationPeer::FromElement(*this))
                    {
                        if (windowId == L"new")
                        {
                            autoPeer.RaiseNotificationEvent(Automation::Peers::AutomationNotificationKind::ActionCompleted,
                                                            Automation::Peers::AutomationNotificationProcessing::ImportantMostRecent,
                                                            RS_(L"TerminalPage_PaneMovedAnnouncement_NewWindow"),
                                                            L"TerminalPageMovePaneToNewWindow" /* unique name for this notification category */);
                        }
                        else
                        {
                            autoPeer.RaiseNotificationEvent(Automation::Peers::AutomationNotificationKind::ActionCompleted,
                                                            Automation::Peers::AutomationNotificationProcessing::ImportantMostRecent,
                                                            RS_fmt(L"TerminalPage_PaneMovedAnnouncement_ExistingWindow2", windowId),
                                                            L"TerminalPageMovePaneToExistingWindow" /* unique name for this notification category */);
                        }
                    }
                    return true;
                }
            }
        }

        // If we are trying to move from the current tab to the current tab do nothing.
        if (_GetFocusedTabIndex() == tabIdx)
        {
            return false;
        }

        // Moving the pane from the current tab might close it, so get the next
        // tab before its index changes.
        if (tabIdx < _tabs.Size())
        {
            auto targetTab = _GetTabImpl(_tabs.GetAt(tabIdx));
            // if the selected tab is not a host of terminals (e.g. settings)
            // don't attempt to add a pane to it.
            if (!targetTab)
            {
                return false;
            }
            auto pane = focusedTab->DetachPane();
            targetTab->AttachPane(pane);
            _SetFocusedTab(*targetTab);

            if (auto autoPeer = Automation::Peers::FrameworkElementAutomationPeer::FromElement(*this))
            {
                const auto tabTitle = targetTab->Title();
                autoPeer.RaiseNotificationEvent(Automation::Peers::AutomationNotificationKind::ActionCompleted,
                                                Automation::Peers::AutomationNotificationProcessing::ImportantMostRecent,
                                                RS_fmt(L"TerminalPage_PaneMovedAnnouncement_ExistingTab", tabTitle),
                                                L"TerminalPageMovePaneToExistingTab" /* unique name for this notification category */);
            }
        }
        else
        {
            auto pane = focusedTab->DetachPane();
            _CreateNewTabFromPane(pane);
            if (auto autoPeer = Automation::Peers::FrameworkElementAutomationPeer::FromElement(*this))
            {
                autoPeer.RaiseNotificationEvent(Automation::Peers::AutomationNotificationKind::ActionCompleted,
                                                Automation::Peers::AutomationNotificationProcessing::ImportantMostRecent,
                                                RS_(L"TerminalPage_PaneMovedAnnouncement_NewTab"),
                                                L"TerminalPageMovePaneToNewTab" /* unique name for this notification category */);
            }
        }

        return true;
    }

    // Detach a tree of panes from this terminal. Helper used for moving panes
    // and tabs to other windows.
    void TerminalPage::_DetachPaneFromWindow(std::shared_ptr<Pane> pane)
    {
        pane->WalkTree([&](auto p) {
            if (const auto& control{ p->GetTerminalControl() })
            {
                _manager.Detach(control);
            }
        });
    }

    void TerminalPage::_DetachTabFromWindow(const winrt::com_ptr<Tab>& tab)
    {
        // Detach the root pane, which will act like the whole tab got detached.
        if (const auto rootPane = tab->GetRootPane())
        {
            _DetachPaneFromWindow(rootPane);
        }
    }

    // Method Description:
    // - Serialize these actions to json, and raise them as a RequestMoveContent
    //   event. Our Window will raise that to the window manager / monarch, who
    //   will dispatch this blob of json back to the window that should handle
    //   this.
    // - `actions` will be emptied into a winrt IVector as a part of this method
    //   and should be expected to be empty after this call.
    void TerminalPage::_MoveContent(std::vector<Settings::Model::ActionAndArgs>&& actions,
                                    const winrt::hstring& windowName,
                                    const uint32_t tabIndex,
                                    const std::optional<winrt::Windows::Foundation::Point>& dragPoint)
    {
        const auto winRtActions{ winrt::single_threaded_vector<ActionAndArgs>(std::move(actions)) };
        const auto str{ ActionAndArgs::Serialize(winRtActions) };
        const auto request = winrt::make_self<RequestMoveContentArgs>(windowName,
                                                                      str,
                                                                      tabIndex);
        if (dragPoint.has_value())
        {
            request->WindowPosition(*dragPoint);
        }
        RequestMoveContent.raise(*this, *request);
    }

    bool TerminalPage::_MoveTab(winrt::com_ptr<Tab> tab, MoveTabArgs args)
    {
        if (!tab)
        {
            return false;
        }

        // If there was a windowId in the action, try to move it to the
        // specified window instead of moving it in our tab row.
        const auto windowId{ args.Window() };
        if (!windowId.empty())
        {
            // if the windowId is the same as our name, do nothing
            if (windowId == WindowProperties().WindowName() ||
                windowId == winrt::to_hstring(WindowProperties().WindowId()))
            {
                return true;
            }

            if (tab)
            {
                auto startupActions = tab->BuildStartupActions(BuildStartupKind::Content);
                _DetachTabFromWindow(tab);
                _MoveContent(std::move(startupActions), windowId, 0);
                _RemoveTab(*tab);
                if (auto autoPeer = Automation::Peers::FrameworkElementAutomationPeer::FromElement(*this))
                {
                    const auto tabTitle = tab->Title();
                    if (windowId == L"new")
                    {
                        autoPeer.RaiseNotificationEvent(Automation::Peers::AutomationNotificationKind::ActionCompleted,
                                                        Automation::Peers::AutomationNotificationProcessing::ImportantMostRecent,
                                                        RS_fmt(L"TerminalPage_TabMovedAnnouncement_NewWindow", tabTitle),
                                                        L"TerminalPageMoveTabToNewWindow" /* unique name for this notification category */);
                    }
                    else
                    {
                        autoPeer.RaiseNotificationEvent(Automation::Peers::AutomationNotificationKind::ActionCompleted,
                                                        Automation::Peers::AutomationNotificationProcessing::ImportantMostRecent,
                                                        RS_fmt(L"TerminalPage_TabMovedAnnouncement_Default", tabTitle, windowId),
                                                        L"TerminalPageMoveTabToExistingWindow" /* unique name for this notification category */);
                    }
                }
                return true;
            }
        }

        const auto direction = args.Direction();
        if (direction != MoveTabDirection::None)
        {
            // Use the requested tab, if provided. Otherwise, use the currently
            // focused tab.
            const auto tabIndex = til::coalesce(_GetTabIndex(*tab),
                                                _GetFocusedTabIndex());
            if (tabIndex)
            {
                const auto currentTabIndex = tabIndex.value();
                const auto delta = direction == MoveTabDirection::Forward ? 1 : -1;
                _TryMoveTab(currentTabIndex, currentTabIndex + delta);
            }
        }

        return true;
    }

    // When the tab's active pane changes, we'll want to lookup a new icon
    // for it. The Title change will be propagated upwards through the tab's
    // PropertyChanged event handler.
    void TerminalPage::_activePaneChanged(winrt::TerminalApp::Tab sender,
                                          Windows::Foundation::IInspectable /*args*/)
    {
        if (const auto tab{ _GetTabImpl(sender) })
        {
            // Possibly update the icon of the tab.
            _UpdateTabIcon(*tab);

            _updateThemeColors();

            // Update the taskbar progress as well. We'll raise our own
            // SetTaskbarProgress event here, to get tell the hosting
            // application to re-query this value from us.
            SetTaskbarProgress.raise(*this, nullptr);

            auto profile = tab->GetFocusedProfile();
            _UpdateBackground(profile);
        }

        _adjustProcessPriorityThrottled->Run();
    }

    uint32_t TerminalPage::NumberOfTabs() const
    {
        return _tabs.Size();
    }

    // Method Description:
    // - Called when it is determined that an existing tab or pane should be
    //   attached to our window. content represents a blob of JSON describing
    //   some startup actions for rebuilding the specified panes. They will
    //   include `__content` properties with the GUID of the existing
    //   ControlInteractivity's we should use, rather than starting new ones.
    // - _MakePane is already enlightened to use the ContentId property to
    //   reattach instead of create new content, so this method simply needs to
    //   parse the JSON and pump it into our action handler. Almost the same as
    //   doing something like `wt -w 0 nt`.
    void TerminalPage::AttachContent(IVector<Settings::Model::ActionAndArgs> args, uint32_t tabIndex)
    {
        if (args == nullptr ||
            args.Size() == 0)
        {
            return;
        }

        const auto& firstAction = args.GetAt(0);
        const bool firstIsSplitPane{ firstAction.Action() == ShortcutAction::SplitPane };

        // `splitPane` allows the user to specify which tab to split. In that
        // case, split specifically the requested pane.
        //
        // If there's not enough tabs, then just turn this pane into a new tab.
        //
        // If the first action is `newTab`, the index is always going to be 0,
        // so don't do anything in that case.
        if (firstIsSplitPane && tabIndex < _tabs.Size())
        {
            _SelectTab(tabIndex);
        }

        for (const auto& action : args)
        {
            _actionDispatch->DoAction(action);
        }

        // After handling all the actions, then re-check the tabIndex. We might
        // have been called as a part of a tab drag/drop. In that case, the
        // tabIndex is actually relevant, and we need to move the tab we just
        // made into position.
        if (!firstIsSplitPane && tabIndex != -1)
        {
            // Move the currently active tab to the requested index Use the
            // currently focused tab index, because we don't know if the new tab
            // opened at the end of the list, or adjacent to the previously
            // active tab. This is affected by the user's "newTabPosition"
            // setting.
            if (const auto focusedTabIndex = _GetFocusedTabIndex())
            {
                const auto source = *focusedTabIndex;
                _TryMoveTab(source, tabIndex);
            }
            // else: This shouldn't really be possible, because the tab we _just_ opened should be active.
        }
    }

    // Method Description:
    // - Split the focused pane of the given tab, either horizontally or vertically, and place the
    //   given pane accordingly
    // Arguments:
    // - tab: The tab that is going to be split.
    // - newPane: the pane to add to our tree of panes
    // - splitDirection: one value from the TerminalApp::SplitDirection enum, indicating how the
    //   new pane should be split from its parent.
    // - splitSize: the size of the split
    void TerminalPage::_SplitPane(const winrt::com_ptr<Tab>& tab,
                                  const SplitDirection splitDirection,
                                  const float splitSize,
                                  std::shared_ptr<Pane> newPane)
    {
        auto activeTab = tab;
        // Clever hack for a crash in startup, with multiple sub-commands. Say
        // you have the following commandline:
        //
        //   wtd nt -p "elevated cmd" ; sp -p "elevated cmd" ; sp -p "Command Prompt"
        //
        // Where "elevated cmd" is an elevated profile.
        //
        // In that scenario, we won't dump off the commandline immediately to an
        // elevated window, because it's got the final unelevated split in it.
        // However, when we get to that command, there won't be a tab yet. So
        // we'd crash right about here.
        //
        // Instead, let's just promote this first split to be a tab instead.
        // Crash avoided, and we don't need to worry about inserting a new-tab
        // command in at the start.
        if (!tab)
        {
            if (_tabs.Size() == 0)
            {
                _CreateNewTabFromPane(newPane);
                return;
            }
            else
            {
                activeTab = _GetFocusedTabImpl();
            }
        }

        // For now, prevent splitting the _settingsTab. We can always revisit this later.
        if (*activeTab == _settingsTab)
        {
            return;
        }

        // If the caller is calling us with the return value of _MakePane
        // directly, it's possible that nullptr was returned, if the connections
        // was supposed to be launched in an elevated window. In that case, do
        // nothing here. We don't have a pane with which to create the split.
        if (!newPane)
        {
            return;
        }
        const auto contentWidth = static_cast<float>(_tabContent.ActualWidth());
        const auto contentHeight = static_cast<float>(_tabContent.ActualHeight());
        const winrt::Windows::Foundation::Size availableSpace{ contentWidth, contentHeight };

        const auto realSplitType = activeTab->PreCalculateCanSplit(splitDirection, splitSize, availableSpace);
        if (!realSplitType)
        {
            return;
        }

        _UnZoomIfNeeded();
        auto [original, newGuy] = activeTab->SplitPane(*realSplitType, splitSize, newPane);

        // After GH#6586, the control will no longer focus itself
        // automatically when it's finished being laid out. Manually focus
        // the control here instead.
        if (_startupState == StartupState::Initialized)
        {
            if (const auto& content{ newGuy->GetContent() })
            {
                content.Focus(FocusState::Programmatic);
            }
        }
    }

    // Method Description:
    // - Switches the split orientation of the currently focused pane.
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::_ToggleSplitOrientation()
    {
        if (const auto tabImpl{ _GetFocusedTabImpl() })
        {
            _UnZoomIfNeeded();
            tabImpl->ToggleSplitOrientation();
        }
    }

    // Method Description:
    // - Attempt to move a separator between panes, as to resize each child on
    //   either size of the separator. See Pane::ResizePane for details.
    // - Moves a separator on the currently focused tab.
    // Arguments:
    // - direction: The direction to move the separator in.
    // Return Value:
    // - <none>
    void TerminalPage::_ResizePane(const ResizeDirection& direction)
    {
        if (const auto tabImpl{ _GetFocusedTabImpl() })
        {
            _UnZoomIfNeeded();
            tabImpl->ResizePane(direction);
        }
    }

    // Method Description:
    // - Move the viewport of the terminal of the currently focused tab up or
    //      down a page. The page length will be dependent on the terminal view height.
    // Arguments:
    // - scrollDirection: ScrollUp will move the viewport up, ScrollDown will move the viewport down
    void TerminalPage::_ScrollPage(ScrollDirection scrollDirection)
    {
        // Do nothing if for some reason, there's no terminal tab in focus. We don't want to crash.
        if (const auto tabImpl{ _GetFocusedTabImpl() })
        {
            if (const auto& control{ _GetActiveControl() })
            {
                const auto termHeight = control.ViewHeight();
                auto scrollDelta = _ComputeScrollDelta(scrollDirection, termHeight);
                tabImpl->Scroll(scrollDelta);
            }
        }
    }

    void TerminalPage::_ScrollToBufferEdge(ScrollDirection scrollDirection)
    {
        if (const auto tabImpl{ _GetFocusedTabImpl() })
        {
            auto scrollDelta = _ComputeScrollDelta(scrollDirection, INT_MAX);
            tabImpl->Scroll(scrollDelta);
        }
    }

    // Method Description:
    // - Gets the title of the currently focused terminal control. If there
    //   isn't a control selected for any reason, returns "Terminal"
    // Arguments:
    // - <none>
    // Return Value:
    // - the title of the focused control if there is one, else "Terminal"
    hstring TerminalPage::Title()
    {
        if (_settings.GlobalSettings().ShowTitleInTitlebar())
        {
            if (const auto tab{ _GetFocusedTab() })
            {
                return L"TabbedTerminal: " + tab.Title();
            }
        }
        return { L"TabbedTerminal" };
    }

    // Method Description:
    // - Handles the special case of providing a text override for the UI shortcut due to VK_OEM issue.
    //      Looks at the flags from the KeyChord modifiers and provides a concatenated string value of all
    //      in the same order that XAML would put them as well.
    // Return Value:
    // - a string representation of the key modifiers for the shortcut
    //NOTE: This needs to be localized with https://github.com/microsoft/terminal/issues/794 if XAML framework issue not resolved before then
    static std::wstring _FormatOverrideShortcutText(VirtualKeyModifiers modifiers)
    {
        std::wstring buffer{ L"" };

        if (WI_IsFlagSet(modifiers, VirtualKeyModifiers::Control))
        {
            buffer += L"Ctrl+";
        }

        if (WI_IsFlagSet(modifiers, VirtualKeyModifiers::Shift))
        {
            buffer += L"Shift+";
        }

        if (WI_IsFlagSet(modifiers, VirtualKeyModifiers::Menu))
        {
            buffer += L"Alt+";
        }

        if (WI_IsFlagSet(modifiers, VirtualKeyModifiers::Windows))
        {
            buffer += L"Win+";
        }

        return buffer;
    }

    // Method Description:
    // - Takes a MenuFlyoutItem and a corresponding KeyChord value and creates the accelerator for UI display.
    //   Takes into account a special case for an error condition for a comma
    // Arguments:
    // - MenuFlyoutItem that will be displayed, and a KeyChord to map an accelerator
    void TerminalPage::_SetAcceleratorForMenuItem(WUX::Controls::MenuFlyoutItem& menuItem,
                                                  const KeyChord& keyChord)
    {
#ifdef DEP_MICROSOFT_UI_XAML_708_FIXED
        // work around https://github.com/microsoft/microsoft-ui-xaml/issues/708 in case of VK_OEM_COMMA
        if (keyChord.Vkey() != VK_OEM_COMMA)
        {
            // use the XAML shortcut to give us the automatic capabilities
            auto menuShortcut = Windows::UI::Xaml::Input::KeyboardAccelerator{};

            // TODO: Modify this when https://github.com/microsoft/terminal/issues/877 is resolved
            menuShortcut.Key(static_cast<Windows::System::VirtualKey>(keyChord.Vkey()));

            // add the modifiers to the shortcut
            menuShortcut.Modifiers(keyChord.Modifiers());

            // add to the menu
            menuItem.KeyboardAccelerators().Append(menuShortcut);
        }
        else // we've got a comma, so need to just use the alternate method
#endif
        {
            // extract the modifier and key to a nice format
            auto overrideString = _FormatOverrideShortcutText(keyChord.Modifiers());
            auto mappedCh = MapVirtualKeyW(keyChord.Vkey(), MAPVK_VK_TO_CHAR);
            if (mappedCh != 0)
            {
                menuItem.KeyboardAcceleratorTextOverride(overrideString + gsl::narrow_cast<wchar_t>(mappedCh));
            }
        }
    }

    // Method Description:
    // - Calculates the appropriate size to snap to in the given direction, for
    //   the given dimension. If the global setting `snapToGridOnResize` is set
    //   to `false`, this will just immediately return the provided dimension,
    //   effectively disabling snapping.
    // - See Pane::CalcSnappedDimension
    float TerminalPage::CalcSnappedDimension(const bool widthOrHeight, const float dimension) const
    {
        if (_settings && _settings.GlobalSettings().SnapToGridOnResize())
        {
            if (const auto tabImpl{ _GetFocusedTabImpl() })
            {
                return tabImpl->CalcSnappedDimension(widthOrHeight, dimension);
            }
        }
        return dimension;
    }

    // Function Description:
    // - This function is called when the `TermControl` requests that we send
    //   it the clipboard's content.
    // - Retrieves the data from the Windows Clipboard and converts it to text.
    // - Shows warnings if the clipboard is too big or contains multiple lines
    //   of text.
    // - Sends the text back to the TermControl through the event's
    //   `HandleClipboardData` member function.
    // - Does some of this in a background thread, as to not hang/crash the UI thread.
    // Arguments:
    // - eventArgs: the PasteFromClipboard event sent from the TermControl
    safe_void_coroutine TerminalPage::_PasteFromClipboardHandler(const IInspectable sender, const PasteFromClipboardEventArgs eventArgs)
    try
    {
        // The old Win32 clipboard API as used below is somewhere in the order of 300-1000x faster than
        // the WinRT one on average, depending on CPU load. Don't use the WinRT clipboard API if you can.
        const auto weakThis = get_weak();
        const auto dispatcher = Dispatcher();
        const auto globalSettings = _settings.GlobalSettings();
        const auto bracketedPaste = eventArgs.BracketedPasteEnabled();
        const auto sourceId = sender.try_as<ControlInteractivity>().Id();

        // GetClipboardData might block for up to 30s for delay-rendered contents.
        co_await winrt::resume_background();

        winrt::hstring text;
        if (const auto clipboard = clipboard::open(nullptr))
        {
            text = clipboard::read();
        }

        if (!bracketedPaste && globalSettings.TrimPaste())
        {
            text = winrt::hstring{ Utils::TrimPaste(text) };
        }

        if (text.empty())
        {
            co_return;
        }

        bool warnMultiLine = false;
        switch (globalSettings.WarnAboutMultiLinePaste())
        {
        case WarnAboutMultiLinePaste::Automatic:
            // NOTE that this is unsafe, because a shell that doesn't support bracketed paste
            // will allow an attacker to enable the mode, not realize that, and then accept
            // the paste as if it was a series of legitimate commands. See GH#13014.
            warnMultiLine = !bracketedPaste;
            break;
        case WarnAboutMultiLinePaste::Always:
            warnMultiLine = true;
            break;
        default:
            warnMultiLine = false;
            break;
        }

        if (warnMultiLine)
        {
            const std::wstring_view view{ text };
            warnMultiLine = view.find_first_of(L"\r\n") != std::wstring_view::npos;
        }

        constexpr std::size_t minimumSizeForWarning = 1024 * 5; // 5 KiB
        const auto warnLargeText = text.size() > minimumSizeForWarning && globalSettings.WarnAboutLargePaste();

        if (warnMultiLine || warnLargeText)
        {
            co_await wil::resume_foreground(dispatcher);

            if (const auto strongThis = weakThis.get())
            {
                // We have to initialize the dialog here to be able to change the text of the text block within it
                std::ignore = FindName(L"MultiLinePasteDialog");

                // WinUI absolutely cannot deal with large amounts of text (at least O(n), possibly O(n^2),
                // so we limit the string length here and add an ellipsis if necessary.
                auto clipboardText = text;
                if (clipboardText.size() > 1024)
                {
                    const std::wstring_view view{ text };
                    // Make sure we don't cut in the middle of a surrogate pair
                    const auto len = til::utf16_iterate_prev(view, 512);
                    clipboardText = til::hstring_format(FMT_COMPILE(L"{}\n…"), view.substr(0, len));
                }

                ClipboardText().Text(std::move(clipboardText));

                // The vertical offset on the scrollbar does not reset automatically, so reset it manually
                ClipboardContentScrollViewer().ScrollToVerticalOffset(0);

                auto warningResult = ContentDialogResult::Primary;
                if (warnMultiLine)
                {
                    warningResult = co_await _ShowMultiLinePasteWarningDialog();
                }
                else if (warnLargeText)
                {
                    warningResult = co_await _ShowLargePasteWarningDialog();
                }

                // Clear the clipboard text so it doesn't lie around in memory
                ClipboardText().Text({});

                if (warningResult != ContentDialogResult::Primary)
                {
                    // user rejected the paste
                    co_return;
                }
            }

            co_await winrt::resume_background();
        }

        // This will end up calling ConptyConnection::WriteInput which calls WriteFile which may block for
        // an indefinite amount of time. Avoid freezes and deadlocks by running this on a background thread.
        assert(!dispatcher.HasThreadAccess());
        eventArgs.HandleClipboardData(text);

        // GH#18821: If broadcast input is active, paste the same text into all other
        // panes on the tab. We do this here (rather than re-reading the
        // clipboard per-pane) so that only one paste warning is shown.
        co_await wil::resume_foreground(dispatcher);
        if (const auto strongThis = weakThis.get())
        {
            if (const auto& tab{ strongThis->_GetFocusedTabImpl() })
            {
                if (tab->TabStatus().IsInputBroadcastActive())
                {
                    tab->GetRootPane()->WalkTree([&](auto&& pane) {
                        if (const auto control = pane->GetTerminalControl())
                        {
                            if (control.ContentId() != sourceId && !control.ReadOnly())
                            {
                                control.RawWriteString(text);
                            }
                        }
                    });
                }
            }
        }
    }
    CATCH_LOG();

    void TerminalPage::_OpenHyperlinkHandler(const IInspectable /*sender*/, const Microsoft::Terminal::Control::OpenHyperlinkEventArgs eventArgs)
    {
        try
        {
            auto parsed = winrt::Windows::Foundation::Uri(eventArgs.Uri());
            if (_IsUriSupported(parsed))
            {
                ShellExecute(nullptr, L"open", eventArgs.Uri().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            else
            {
                _ShowCouldNotOpenDialog(RS_(L"UnsupportedSchemeText"), eventArgs.Uri());
            }
        }
        catch (...)
        {
            LOG_CAUGHT_EXCEPTION();
            _ShowCouldNotOpenDialog(RS_(L"InvalidUriText"), eventArgs.Uri());
        }
    }

    // Method Description:
    // - Opens up a dialog box explaining why we could not open a URI
    // Arguments:
    // - The reason (unsupported scheme, invalid uri, potentially more in the future)
    // - The uri
    void TerminalPage::_ShowCouldNotOpenDialog(winrt::hstring reason, winrt::hstring uri)
    {
        if (auto presenter{ _dialogPresenter.get() })
        {
            // FindName needs to be called first to actually load the xaml object
            auto unopenedUriDialog = FindName(L"CouldNotOpenUriDialog").try_as<WUX::Controls::ContentDialog>();

            // Insert the reason and the URI
            CouldNotOpenUriReason().Text(reason);
            UnopenedUri().Text(uri);

            // Show the dialog
            presenter.ShowDialog(unopenedUriDialog);
        }
    }

    // Method Description:
    // - Determines if the given URI is currently supported
    // Arguments:
    // - The parsed URI
    // Return value:
    // - True if we support it, false otherwise
    bool TerminalPage::_IsUriSupported(const winrt::Windows::Foundation::Uri& parsedUri)
    {
        if (parsedUri.SchemeName() == L"http" || parsedUri.SchemeName() == L"https")
        {
            return true;
        }
        if (parsedUri.SchemeName() == L"file")
        {
            const auto host = parsedUri.Host();
            // If no hostname was provided or if the hostname was "localhost", Host() will return an empty string
            // and we allow it
            if (host == L"")
            {
                return true;
            }

            // GH#10188: WSL paths are okay. We'll let those through.
            if (host == L"wsl$" || host == L"wsl.localhost")
            {
                return true;
            }

            // TODO: by the OSC 8 spec, if a hostname (other than localhost) is provided, we _should_ be
            // comparing that value against what is returned by GetComputerNameExW and making sure they match.
            // However, ShellExecute does not seem to be happy with file URIs of the form
            //          file://{hostname}/path/to/file.ext
            // and so while we could do the hostname matching, we do not know how to actually open the URI
            // if its given in that form. So for now we ignore all hostnames other than localhost
            return false;
        }

        // In this case, the app manually output a URI other than file:// or
        // http(s)://. We'll trust the user knows what they're doing when
        // clicking on those sorts of links.
        // See discussion in GH#7562 for more details.
        return true;
    }

    // Important! Don't take this eventArgs by reference, we need to extend the
    // lifetime of it to the other side of the co_await!
    safe_void_coroutine TerminalPage::_ControlNoticeRaisedHandler(const IInspectable /*sender*/,
                                                                  const Microsoft::Terminal::Control::NoticeEventArgs eventArgs)
    {
        auto weakThis = get_weak();
        co_await wil::resume_foreground(Dispatcher());
        if (auto page = weakThis.get())
        {
            auto message = eventArgs.Message();

            winrt::hstring title;

            switch (eventArgs.Level())
            {
            case NoticeLevel::Debug:
                title = RS_(L"NoticeDebug"); //\xebe8
                break;
            case NoticeLevel::Info:
                title = RS_(L"NoticeInfo"); // \xe946
                break;
            case NoticeLevel::Warning:
                title = RS_(L"NoticeWarning"); //\xe7ba
                break;
            case NoticeLevel::Error:
                title = RS_(L"NoticeError"); //\xe783
                break;
            }

            page->_ShowControlNoticeDialog(title, message);
        }
    }

    void TerminalPage::_ShowControlNoticeDialog(const winrt::hstring& title, const winrt::hstring& message)
    {
        if (auto presenter{ _dialogPresenter.get() })
        {
            // FindName needs to be called first to actually load the xaml object
            auto controlNoticeDialog = FindName(L"ControlNoticeDialog").try_as<WUX::Controls::ContentDialog>();

            ControlNoticeDialog().Title(winrt::box_value(title));

            // Insert the message
            NoticeMessage().Text(message);

            // Show the dialog
            presenter.ShowDialog(controlNoticeDialog);
        }
    }

    // Method Description:
    // - Copy text from the focused terminal to the Windows Clipboard
    // Arguments:
    // - dismissSelection: if not enabled, copying text doesn't dismiss the selection
    // - singleLine: if enabled, copy contents as a single line of text
    // - withControlSequences: if enabled, the copied plain text contains color/style ANSI escape codes from the selection
    // - formats: dictate which formats need to be copied
    // Return Value:
    // - true iff we we able to copy text (if a selection was active)
    bool TerminalPage::_CopyText(const bool dismissSelection, const bool singleLine, const bool withControlSequences, const CopyFormat formats)
    {
        if (const auto& control{ _GetActiveControl() })
        {
            return control.CopySelectionToClipboard(dismissSelection, singleLine, withControlSequences, formats);
        }
        return false;
    }

    // Method Description:
    // - Send an event (which will be caught by AppHost) to set the progress indicator on the taskbar
    // Arguments:
    // - sender (not used)
    // - eventArgs: the arguments specifying how to set the progress indicator
    safe_void_coroutine TerminalPage::_SetTaskbarProgressHandler(const IInspectable /*sender*/, const IInspectable /*eventArgs*/)
    {
        const auto weak = get_weak();
        co_await wil::resume_foreground(Dispatcher());
        if (const auto strong = weak.get())
        {
            SetTaskbarProgress.raise(*this, nullptr);
        }
    }

    // Method Description:
    // - Send an event (which will be caught by AppHost) to change the show window state of the entire hosting window
    // Arguments:
    // - sender (not used)
    // - args: the arguments specifying how to set the display status to ShowWindow for our window handle
    void TerminalPage::_ShowWindowChangedHandler(const IInspectable /*sender*/, const Microsoft::Terminal::Control::ShowWindowArgs args)
    {
        ShowWindowChanged.raise(*this, args);
    }

    Windows::Foundation::IAsyncOperation<IVectorView<MatchResult>> TerminalPage::_FindPackageAsync(hstring query)
    {
        const PackageManager packageManager = WindowsPackageManagerFactory::CreatePackageManager();
        PackageCatalogReference catalogRef{
            packageManager.GetPredefinedPackageCatalog(PredefinedPackageCatalog::OpenWindowsCatalog)
        };
        catalogRef.PackageCatalogBackgroundUpdateInterval(std::chrono::hours(24));

        ConnectResult connectResult{ nullptr };
        for (int retries = 0;;)
        {
            connectResult = catalogRef.Connect();
            if (connectResult.Status() == ConnectResultStatus::Ok)
            {
                break;
            }

            if (++retries == 3)
            {
                co_return nullptr;
            }
        }

        PackageCatalog catalog = connectResult.PackageCatalog();
        PackageMatchFilter filter = WindowsPackageManagerFactory::CreatePackageMatchFilter();
        filter.Value(query);
        filter.Field(PackageMatchField::Command);
        filter.Option(PackageFieldMatchOption::Equals);

        FindPackagesOptions options = WindowsPackageManagerFactory::CreateFindPackagesOptions();
        options.Filters().Append(filter);
        options.ResultLimit(20);

        const auto result = co_await catalog.FindPackagesAsync(options);
        const IVectorView<MatchResult> pkgList = result.Matches();
        co_return pkgList;
    }

    Windows::Foundation::IAsyncAction TerminalPage::_SearchMissingCommandHandler(const IInspectable /*sender*/, const Microsoft::Terminal::Control::SearchMissingCommandEventArgs args)
    {
        if (!Feature_QuickFix::IsEnabled())
        {
            co_return;
        }

        const auto weak = get_weak();
        const auto dispatcher = Dispatcher();

        // All of the code until resume_foreground is static and
        // doesn't touch `this`, so we don't need weak/strong_ref.
        co_await winrt::resume_background();

        // no packages were found, nothing to suggest
        const auto pkgList = co_await _FindPackageAsync(args.MissingCommand());
        if (!pkgList || pkgList.Size() == 0)
        {
            co_return;
        }

        std::vector<hstring> suggestions;
        suggestions.reserve(pkgList.Size());
        for (const auto& pkg : pkgList)
        {
            // --id and --source ensure we don't collide with another package catalog
            suggestions.emplace_back(fmt::format(FMT_COMPILE(L"winget install --id {} -s winget"), pkg.CatalogPackage().Id()));
        }

        co_await wil::resume_foreground(dispatcher);
        const auto strong = weak.get();
        if (!strong)
        {
            co_return;
        }

        auto term = _GetActiveControl();
        if (!term)
        {
            co_return;
        }
        term.UpdateWinGetSuggestions(single_threaded_vector<hstring>(std::move(suggestions)));
        term.RefreshQuickFixMenu();
    }

    void TerminalPage::_WindowSizeChanged(const IInspectable sender, const Microsoft::Terminal::Control::WindowSizeChangedEventArgs args)
    {
        // Raise if:
        // - Not in quake mode
        // - Not in fullscreen
        // - Only one tab exists
        // - Only one pane exists
        // else:
        // - Reset conpty to its original size back
        if (!WindowProperties().IsQuakeWindow() && !Fullscreen() &&
            NumberOfTabs() == 1 && _GetFocusedTabImpl()->GetLeafPaneCount() == 1)
        {
            WindowSizeChanged.raise(*this, args);
        }
        else if (const auto& control{ sender.try_as<TermControl>() })
        {
            const auto& connection = control.Connection();

            if (const auto& conpty{ connection.try_as<TerminalConnection::ConptyConnection>() })
            {
                conpty.ResetSize();
            }
        }
    }

    void TerminalPage::_copyToClipboard(const IInspectable, const WriteToClipboardEventArgs args) const
    {
        if (const auto clipboard = clipboard::open(_hostingHwnd.value_or(nullptr)))
        {
            const auto plain = args.Plain();
            const auto html = args.Html();
            const auto rtf = args.Rtf();

            clipboard::write(
                { plain.data(), plain.size() },
                { reinterpret_cast<const char*>(html.data()), html.size() },
                { reinterpret_cast<const char*>(rtf.data()), rtf.size() });
        }
    }

    // Method Description:
    // - Paste text from the Windows Clipboard to the focused terminal
    void TerminalPage::_PasteText()
    {
        if (const auto& control{ _GetActiveControl() })
        {
            control.PasteTextFromClipboard();
        }
    }

    // Function Description:
    // - Called when the settings button is clicked. ShellExecutes the settings
    //   file, as to open it in the default editor for .json files. Does this in
    //   a background thread, as to not hang/crash the UI thread.
    safe_void_coroutine TerminalPage::_LaunchSettings(const SettingsTarget target)
    {
        if (target == SettingsTarget::SettingsUI)
        {
            OpenSettingsUI();
        }
        else
        {
            // This will switch the execution of the function to a background (not
            // UI) thread. This is IMPORTANT, because the Windows.Storage API's
            // (used for retrieving the path to the file) will crash on the UI
            // thread, because the main thread is a STA.
            //
            // NOTE: All remaining code of this function doesn't touch `this`, so we don't need weak/strong_ref.
            // NOTE NOTE: Don't touch `this` when you make changes here.
            co_await winrt::resume_background();

            auto openFile = [](const auto& filePath) {
                HINSTANCE res = ShellExecute(nullptr, nullptr, filePath.c_str(), nullptr, nullptr, SW_SHOW);
                if (static_cast<int>(reinterpret_cast<uintptr_t>(res)) <= 32)
                {
                    ShellExecute(nullptr, nullptr, L"notepad", filePath.c_str(), nullptr, SW_SHOW);
                }
            };

            auto openFolder = [](const auto& filePath) {
                HINSTANCE res = ShellExecute(nullptr, nullptr, filePath.c_str(), nullptr, nullptr, SW_SHOW);
                if (static_cast<int>(reinterpret_cast<uintptr_t>(res)) <= 32)
                {
                    ShellExecute(nullptr, nullptr, L"open", filePath.c_str(), nullptr, SW_SHOW);
                }
            };

            switch (target)
            {
            case SettingsTarget::DefaultsFile:
                openFile(CascadiaSettings::DefaultSettingsPath());
                break;
            case SettingsTarget::SettingsFile:
                openFile(CascadiaSettings::SettingsPath());
                break;
            case SettingsTarget::Directory:
                openFolder(CascadiaSettings::SettingsDirectory());
                break;
            case SettingsTarget::AllFiles:
                openFile(CascadiaSettings::DefaultSettingsPath());
                openFile(CascadiaSettings::SettingsPath());
                break;
            }
        }
    }

    // Method Description:
    // - Responds to the TabView control's Tab Closing event by removing
    //      the indicated tab from the set and focusing another one.
    //      The event is cancelled so App maintains control over the
    //      items in the tabview.
    // Arguments:
    // - sender: the control that originated this event
    // - eventArgs: the event's constituent arguments
    void TerminalPage::_OnTabCloseRequested(const IInspectable& /*sender*/, const MUX::Controls::TabViewTabCloseRequestedEventArgs& eventArgs)
    {
        const auto tabViewItem = eventArgs.Tab();
        if (auto tab{ _GetTabByTabViewItem(tabViewItem) })
        {
            _HandleCloseTabRequested(tab);
        }
    }

    TermControl TerminalPage::_CreateNewControlAndContent(const Settings::TerminalSettingsCreateResult& settings, const ITerminalConnection& connection)
    {
        // Do any initialization that needs to apply to _every_ TermControl we
        // create here.
        const auto content = _manager.CreateCore(*settings.DefaultSettings(), settings.UnfocusedSettings().try_as<IControlAppearance>(), connection);
        const TermControl control{ content };
        return _SetupControl(control);
    }

    TermControl TerminalPage::_AttachControlToContent(const uint64_t& contentId)
    {
        if (const auto& content{ _manager.TryLookupCore(contentId) })
        {
            // We have to pass in our current keybindings, because that's an
            // object that belongs to this TerminalPage, on this thread. If we
            // don't, then when we move the content to another thread, and it
            // tries to handle a key, it'll callback on the original page's
            // stack, inevitably resulting in a wrong_thread
            return _SetupControl(TermControl::NewControlByAttachingContent(content));
        }
        return nullptr;
    }

    TermControl TerminalPage::_SetupControl(const TermControl& term)
    {
        // GH#12515: ConPTY assumes it's hidden at the start. If we're not, let it know now.
        if (_visible)
        {
            term.WindowVisibilityChanged(_visible);
        }

        // Even in the case of re-attaching content from another window, this
        // will correctly update the control's owning HWND
        if (_hostingHwnd.has_value())
        {
            term.OwningHwnd(reinterpret_cast<uint64_t>(*_hostingHwnd));
        }

        term.KeyBindings(*_bindings);

        _RegisterTerminalEvents(term);
        return term;
    }

    // Method Description:
    // - Creates a pane and returns a shared_ptr to it
    // - The caller should handle where the pane goes after creation,
    //   either to split an already existing pane or to create a new tab with it
    // Arguments:
    // - newTerminalArgs: an object that may contain a blob of parameters to
    //   control which profile is created and with possible other
    //   configurations. See CascadiaSettings::BuildSettings for more details.
    // - sourceTab: an optional tab reference that indicates that the created
    //   pane should be a duplicate of the tab's focused pane
    // - existingConnection: optionally receives a connection from the outside
    //   world instead of attempting to create one
    // Return Value:
    // - If the newTerminalArgs required us to open the pane as a new elevated
    //   connection, then we'll return nullptr. Otherwise, we'll return a new
    //   Pane for this connection.
    std::shared_ptr<Pane> TerminalPage::_MakeTerminalPane(const NewTerminalArgs& newTerminalArgs,
                                                          const winrt::TerminalApp::Tab& sourceTab,
                                                          TerminalConnection::ITerminalConnection existingConnection)
    {
        // Intercept WEB: and REPARENT: commandlines to create special pane types
        if (newTerminalArgs)
        {
            auto cmdline = newTerminalArgs.Commandline();
            if (!cmdline.empty())
            {
                std::wstring_view cmd{ cmdline };
                if (cmd.starts_with(L"WEB:"))
                {
                    auto url = winrt::hstring(cmd.substr(4));
                    winrt::hstring title = L"Web";
                    try { title = Windows::Foundation::Uri(url).Host(); } catch (...) {}
                    auto content = winrt::make<WebViewPaneContent>(url, title);
                    return std::make_shared<Pane>(content);
                }
                else if (cmd.starts_with(L"REPARENT:"))
                {
                    auto exe = winrt::hstring(cmd.substr(9));
                    auto content = winrt::make<Win32AppPaneContent>(exe, exe);
                    return std::make_shared<Pane>(content);
                }
            }
        }

        // First things first - Check for making a pane from content ID.
        if (newTerminalArgs &&
            newTerminalArgs.ContentId() != 0)
        {
            // Don't need to worry about duplicating or anything - we'll
            // serialize the actual profile's GUID along with the content guid.
            const auto& profile = _settings.GetProfileForArgs(newTerminalArgs);
            const auto control = _AttachControlToContent(newTerminalArgs.ContentId());
            auto paneContent{ winrt::make<TerminalPaneContent>(profile, _terminalSettingsCache, control) };
            return std::make_shared<Pane>(paneContent);
        }

        Settings::TerminalSettingsCreateResult controlSettings{ nullptr };
        Profile profile{ nullptr };

        if (const auto& tabImpl{ _GetTabImpl(sourceTab) })
        {
            profile = tabImpl->GetFocusedProfile();
            if (profile)
            {
                // TODO GH#5047 If we cache the NewTerminalArgs, we no longer need to do this.
                profile = GetClosestProfileForDuplicationOfProfile(profile);
                controlSettings = Settings::TerminalSettings::CreateWithProfile(_settings, profile);
                const auto workingDirectory = tabImpl->GetActiveTerminalControl().WorkingDirectory();
                const auto validWorkingDirectory = !workingDirectory.empty();
                if (validWorkingDirectory)
                {
                    controlSettings.DefaultSettings()->StartingDirectory(workingDirectory);
                }
            }
        }
        if (!profile)
        {
            profile = _settings.GetProfileForArgs(newTerminalArgs);
            controlSettings = Settings::TerminalSettings::CreateWithNewTerminalArgs(_settings, newTerminalArgs);
        }

        // Try to handle auto-elevation
        if (_maybeElevate(newTerminalArgs, controlSettings, profile))
        {
            return nullptr;
        }

        const auto sessionId = controlSettings.DefaultSettings()->SessionId();
        const auto hasSessionId = sessionId != winrt::guid{};

        auto connection = existingConnection ? existingConnection : _CreateConnectionFromSettings(profile, *controlSettings.DefaultSettings(), hasSessionId);
        if (existingConnection)
        {
            connection.Resize(controlSettings.DefaultSettings()->InitialRows(), controlSettings.DefaultSettings()->InitialCols());
        }

        TerminalConnection::ITerminalConnection debugConnection{ nullptr };
        if (_settings.GlobalSettings().DebugFeaturesEnabled())
        {
            const auto window = CoreWindow::GetForCurrentThread();
            const auto rAltState = window.GetKeyState(VirtualKey::RightMenu);
            const auto lAltState = window.GetKeyState(VirtualKey::LeftMenu);
            const auto bothAltsPressed = WI_IsFlagSet(lAltState, CoreVirtualKeyStates::Down) &&
                                         WI_IsFlagSet(rAltState, CoreVirtualKeyStates::Down);
            if (bothAltsPressed)
            {
                std::tie(connection, debugConnection) = OpenDebugTapConnection(connection);
            }
        }

        const auto control = _CreateNewControlAndContent(controlSettings, connection);

        if (hasSessionId)
        {
            using namespace std::string_view_literals;

            const auto settingsDir = CascadiaSettings::SettingsDirectory();
            const auto admin = IsRunningElevated();
            const auto filenamePrefix = admin ? L"elevated_"sv : L"buffer_"sv;
            const auto path = fmt::format(FMT_COMPILE(L"{}\\{}{}.txt"), settingsDir, filenamePrefix, sessionId);
            control.RestoreFromPath(path);
        }

        auto paneContent{ winrt::make<TerminalPaneContent>(profile, _terminalSettingsCache, control) };

        auto resultPane = std::make_shared<Pane>(paneContent);

        if (debugConnection) // this will only be set if global debugging is on and tap is active
        {
            auto newControl = _CreateNewControlAndContent(controlSettings, debugConnection);
            // Split (auto) with the debug tap.
            auto debugContent{ winrt::make<TerminalPaneContent>(profile, _terminalSettingsCache, newControl) };
            auto debugPane = std::make_shared<Pane>(debugContent);

            // Since we're doing this split directly on the pane (instead of going through Tab,
            // we need to handle the panes 'active' states

            // Set the pane we're splitting to active (otherwise Split will not do anything)
            resultPane->SetActive();
            auto [original, _] = resultPane->Split(SplitDirection::Automatic, 0.5f, debugPane);

            // Set the non-debug pane as active
            resultPane->ClearActive();
            original->SetActive();
        }

        return resultPane;
    }

    // NOTE: callers of _MakePane should be able to accept nullptr as a return
    namespace
    {
        void WriteLaunchLog(std::wstring_view msg)
        {
            try
            {
                static std::mutex s_logMtx;
                std::lock_guard<std::mutex> lock(s_logMtx);
                std::filesystem::path logPath;
                try
                {
                    const auto localFolder = Windows::Storage::ApplicationData::Current().LocalFolder().Path();
                    logPath = std::filesystem::path{ std::wstring_view{ localFolder } } / L"launch.log";
                }
                catch (...)
                {
                    wchar_t* lad = nullptr;
                    size_t len = 0;
                    if (_wdupenv_s(&lad, &len, L"LOCALAPPDATA") == 0 && lad)
                    {
                        logPath = std::filesystem::path(lad) / L"TabbedTerminal" / L"launch.log";
                        std::free(lad);
                    }
                }
                if (logPath.empty()) return;
                std::error_code ec;
                std::filesystem::create_directories(logPath.parent_path(), ec);
                if (std::filesystem::exists(logPath, ec) && std::filesystem::file_size(logPath, ec) > 256 * 1024)
                {
                    std::filesystem::remove(logPath, ec);
                }
                SYSTEMTIME st{};
                GetLocalTime(&st);
                wchar_t ts[64];
                swprintf_s(ts, L"[%04u-%02u-%02u %02u:%02u:%02u.%03u] ",
                           st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
                std::wofstream out(logPath, std::ios::app);
                if (out.is_open())
                {
                    out << ts << msg << L"\n";
                }
            }
            catch (...) {}
        }
    }

    // value gracefully.
    std::shared_ptr<Pane> TerminalPage::_MakePane(const INewContentArgs& contentArgs,
                                                  const winrt::TerminalApp::Tab& sourceTab,
                                                  TerminalConnection::ITerminalConnection existingConnection)

    {
        const auto& newTerminalArgs{ contentArgs.try_as<NewTerminalArgs>() };
        if (contentArgs == nullptr || newTerminalArgs != nullptr || contentArgs.Type().empty())
        {
            // Terminals are of course special, and have to deal with debug taps, duplicating the tab, etc.
            return _MakeTerminalPane(newTerminalArgs, sourceTab, existingConnection);
        }

        IPaneContent content{ nullptr };

        const auto& paneType{ contentArgs.Type() };
        if (paneType == L"scratchpad")
        {
            const auto& scratchPane{ winrt::make_self<ScratchpadContent>() };

            // This is maybe a little wacky - add our key event handler to the pane
            // we made. So that we can get actions for keys that the content didn't
            // handle.
            scratchPane->GetRoot().KeyDown({ get_weak(), &TerminalPage::_KeyDownHandler });

            content = *scratchPane;
        }
        else if (paneType == L"settings")
        {
            content = _makeSettingsContent();
        }
        else if (paneType == L"snippets")
        {
            // Prevent the user from opening a bunch of snippets panes.
            //
            // Look at the focused tab, and if it already has one, then just focus it.
            if (const auto& focusedTab{ _GetFocusedTabImpl() })
            {
                const auto rootPane{ focusedTab->GetRootPane() };
                const bool found = rootPane == nullptr ? false : rootPane->WalkTree([](const auto& p) -> bool {
                    if (const auto& snippets{ p->GetContent().try_as<SnippetsPaneContent>() })
                    {
                        snippets->Focus(FocusState::Programmatic);
                        return true;
                    }
                    return false;
                });
                // Bail out if we already found one.
                if (found)
                {
                    return nullptr;
                }
            }

            const auto& tasksContent{ winrt::make_self<SnippetsPaneContent>() };
            tasksContent->UpdateSettings(_settings);
            tasksContent->GetRoot().KeyDown({ this, &TerminalPage::_KeyDownHandler });
            tasksContent->DispatchCommandRequested({ this, &TerminalPage::_OnDispatchCommandRequested });
            if (const auto& termControl{ _GetActiveControl() })
            {
                tasksContent->SetLastActiveControl(termControl);
            }

            content = *tasksContent;
        }
        else if (paneType == L"x-markdown")
        {
            if (Feature_MarkdownPane::IsEnabled())
            {
                const auto& markdownContent{ winrt::make_self<MarkdownPaneContent>(L"") };
                markdownContent->UpdateSettings(_settings);
                markdownContent->GetRoot().KeyDown({ this, &TerminalPage::_KeyDownHandler });

                // This one doesn't use DispatchCommand, because we don't create
                // Command's freely at runtime like we do with just plain old actions.
                markdownContent->DispatchActionRequested([weak = get_weak()](const auto& sender, const auto& actionAndArgs) {
                    if (const auto& page{ weak.get() })
                    {
                        page->_actionDispatch->DoAction(sender, actionAndArgs);
                    }
                });
                if (const auto& termControl{ _GetActiveControl() })
                {
                    markdownContent->SetLastActiveControl(termControl);
                }

                content = *markdownContent;
            }
        }
        else if (paneType.size() > 4 && std::wstring_view{ paneType }.substr(0, 4) == L"WEB:")
        {
            const std::wstring url{ std::wstring_view{ paneType }.substr(4) };
            std::wstring title = L"Web";
            std::wstring low = url;
            std::transform(low.begin(), low.end(), low.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
            if (low.find(L"chatgpt.com") != std::wstring::npos || low.find(L"openai.com") != std::wstring::npos)
            {
                title = L"ChatGPT";
            }
            else if (low.find(L"github.com") != std::wstring::npos)
            {
                title = L"GitHub";
            }
            else if (low.find(L"192.168.0.") != std::wstring::npos)
            {
                title = L"PIOS";
            }
            WriteLaunchLog(L"_MakePane restoring WEB tab: " + url);
            const auto webContent = winrt::make_self<WebViewPaneContent>(winrt::hstring{ url }, winrt::hstring{ title });
            content = *webContent;
        }

        if (!content)
        {
            WriteLaunchLog(L"_MakePane WARNING: unsupported paneType '" + std::wstring{ paneType } + L"', returning nullptr");
            return nullptr;
        }

        return std::make_shared<Pane>(content);
    }

    void TerminalPage::_restartPaneConnection(
        const TerminalApp::TerminalPaneContent& paneContent,
        const winrt::Windows::Foundation::IInspectable&)
    {
        // Note: callers are likely passing in `nullptr` as the args here, as
        // the TermControl.RestartTerminalRequested event doesn't actually pass
        // any args upwards itself. If we ever change this, make sure you check
        // for nulls
        if (const auto& connection{ _duplicateConnectionForRestart(paneContent) })
        {
            paneContent.GetTermControl().Connection(connection);
            connection.Start();
        }
    }

    // Method Description:
    // - Sets background image and applies its settings (stretch, opacity and alignment)
    // - Checks path validity
    // Arguments:
    // - newAppearance
    // Return Value:
    // - <none>
    void TerminalPage::_SetBackgroundImage(const winrt::Microsoft::Terminal::Settings::Model::IAppearanceConfig& newAppearance)
    {
        if (!_settings.GlobalSettings().UseBackgroundImageForWindow())
        {
            _tabContent.Background(nullptr);
            return;
        }

        const auto path = newAppearance.BackgroundImagePath().Resolved();
        if (path.empty())
        {
            _tabContent.Background(nullptr);
            return;
        }

        Windows::Foundation::Uri imageUri{ nullptr };
        try
        {
            imageUri = Windows::Foundation::Uri{ path };
        }
        catch (...)
        {
            LOG_CAUGHT_EXCEPTION();
            _tabContent.Background(nullptr);
            return;
        }
        // Check if the image brush is already pointing to the image
        // in the modified settings; if it isn't (or isn't there),
        // set a new image source for the brush

        auto brush = _tabContent.Background().try_as<Media::ImageBrush>();
        Media::Imaging::BitmapImage imageSource = brush == nullptr ? nullptr : brush.ImageSource().try_as<Media::Imaging::BitmapImage>();

        if (imageSource == nullptr ||
            imageSource.UriSource() == nullptr ||
            !imageSource.UriSource().Equals(imageUri))
        {
            Media::ImageBrush b{};
            // Note that BitmapImage handles the image load asynchronously,
            // which is especially important since the image
            // may well be both large and somewhere out on the
            // internet.
            Media::Imaging::BitmapImage image(imageUri);
            b.ImageSource(image);
            _tabContent.Background(b);
        }

        // Pull this into a separate block. If the image didn't change, but the
        // properties of the image did, we should still update them.
        if (const auto newBrush{ _tabContent.Background().try_as<Media::ImageBrush>() })
        {
            newBrush.Stretch(newAppearance.BackgroundImageStretchMode());
            newBrush.Opacity(newAppearance.BackgroundImageOpacity());
        }
    }

    // Method Description:
    // - Hook up keybindings, and refresh the UI of the terminal.
    //   This includes update the settings of all the tabs according
    //   to their profiles, update the title and icon of each tab, and
    //   finally create the tab flyout
    void TerminalPage::_RefreshUIForSettingsReload()
    {
        // Re-wire the keybindings to their handlers, as we'll have created a
        // new AppKeyBindings object.
        _HookupKeyBindings(_settings.ActionMap());

        // Refresh UI elements

        // Recreate the TerminalSettings cache here. We'll use that as we're
        // updating terminal panes, so that we don't have to build a _new_
        // TerminalSettings for every profile we update - we can just look them
        // up the previous ones we built.
        _terminalSettingsCache->Reset(_settings);

        for (const auto& tab : _tabs)
        {
            if (auto tabImpl{ _GetTabImpl(tab) })
            {
                // Let the tab know that there are new settings. It's up to each content to decide what to do with them.
                tabImpl->UpdateSettings(_settings);

                // Update the icon of the tab for the currently focused profile in that tab.
                // Only do this for TerminalTabs. Other types of tabs won't have multiple panes
                // and profiles so the Title and Icon will be set once and only once on init.
                _UpdateTabIcon(*tabImpl);

                // Force the TerminalTab to re-grab its currently active control's title.
                tabImpl->UpdateTitle();
            }

            auto tabImpl{ winrt::get_self<Tab>(tab) };
            tabImpl->SetActionMap(_settings.ActionMap());
        }

        if (const auto focusedTab{ _GetFocusedTabImpl() })
        {
            if (const auto profile{ focusedTab->GetFocusedProfile() })
            {
                _SetBackgroundImage(profile.DefaultAppearance());
            }
        }

        // repopulate the new tab button's flyout with entries for each
        // profile, which might have changed
        _UpdateTabWidthMode();
        _CreateNewTabFlyout();

        // Reload the current value of alwaysOnTop from the settings file. This
        // will let the user hot-reload this setting, but any runtime changes to
        // the alwaysOnTop setting will be lost.
        _isAlwaysOnTop = _settings.GlobalSettings().AlwaysOnTop();
        AlwaysOnTopChanged.raise(*this, nullptr);

        _showTabsFullscreen = _settings.GlobalSettings().ShowTabsFullscreen();

        // Settings AllowDependentAnimations will affect whether animations are
        // enabled application-wide, so we don't need to check it each time we
        // want to create an animation.
        WUX::Media::Animation::Timeline::AllowDependentAnimations(!_settings.GlobalSettings().DisableAnimations());

        _tabRow.ShowElevationShield(IsRunningElevated() && _settings.GlobalSettings().ShowAdminShield());

        Media::SolidColorBrush transparent{ Windows::UI::Colors::Transparent() };
        _tabView.Background(transparent);

        ////////////////////////////////////////////////////////////////////////
        // Begin Theme handling
        _updateThemeColors();

        _updateAllTabCloseButtons();

        // The user may have changed the "show title in titlebar" setting.
        TitleChanged.raise(*this, nullptr);
    }

    void TerminalPage::_updateAllTabCloseButtons()
    {
        // Update the state of the CloseButtonOverlayMode property of
        // our TabView, to match the tab.showCloseButton property in the theme.
        //
        // Also update every tab's individual IsClosable to match the same property.
        const auto theme = _settings.GlobalSettings().CurrentTheme();
        const auto visibility = (theme && theme.Tab()) ?
                                    theme.Tab().ShowCloseButton() :
                                    Settings::Model::TabCloseButtonVisibility::Always;

        _tabItemMiddleClickHookEnabled = visibility == Settings::Model::TabCloseButtonVisibility::Never;

        for (const auto& tab : _tabs)
        {
            tab.CloseButtonVisibility(visibility);
        }

        switch (visibility)
        {
        case Settings::Model::TabCloseButtonVisibility::Never:
            _tabView.CloseButtonOverlayMode(MUX::Controls::TabViewCloseButtonOverlayMode::Auto);
            break;
        case Settings::Model::TabCloseButtonVisibility::Hover:
            _tabView.CloseButtonOverlayMode(MUX::Controls::TabViewCloseButtonOverlayMode::OnPointerOver);
            break;
        case Settings::Model::TabCloseButtonVisibility::ActiveOnly:
        default:
            _tabView.CloseButtonOverlayMode(MUX::Controls::TabViewCloseButtonOverlayMode::Always);
            break;
        }
    }

    // Method Description:
    // - Sets the initial actions to process on startup. We'll make a copy of
    //   this list, and process these actions when we're loaded.
    // - This function will have no effective result after Create() is called.
    // Arguments:
    // - actions: a list of Actions to process on startup.
    // Return Value:
    // - <none>
    void TerminalPage::SetStartupActions(std::vector<ActionAndArgs> actions)
    {
        _startupActions = std::move(actions);
    }

    void TerminalPage::SetStartupConnection(ITerminalConnection connection)
    {
        _startupConnection = std::move(connection);
    }

    winrt::TerminalApp::IDialogPresenter TerminalPage::DialogPresenter() const
    {
        return _dialogPresenter.get();
    }

    void TerminalPage::DialogPresenter(winrt::TerminalApp::IDialogPresenter dialogPresenter)
    {
        _dialogPresenter = dialogPresenter;
    }

    // Method Description:
    // - Get the combined taskbar state for the page. This is the combination of
    //   all the states of all the tabs, which are themselves a combination of
    //   all their panes. Taskbar states are given a priority based on the rules
    //   in:
    //   https://docs.microsoft.com/en-us/windows/win32/api/shobjidl_core/nf-shobjidl_core-itaskbarlist3-setprogressstate
    //   under "How the Taskbar Button Chooses the Progress Indicator for a Group"
    // Arguments:
    // - <none>
    // Return Value:
    // - A TaskbarState object representing the combined taskbar state and
    //   progress percentage of all our tabs.
    winrt::TerminalApp::TaskbarState TerminalPage::TaskbarState() const
    {
        auto state{ winrt::make<winrt::TerminalApp::implementation::TaskbarState>() };

        for (const auto& tab : _tabs)
        {
            if (auto tabImpl{ _GetTabImpl(tab) })
            {
                auto tabState{ tabImpl->GetCombinedTaskbarState() };
                // lowest priority wins
                if (tabState.Priority() < state.Priority())
                {
                    state = tabState;
                }
            }
        }

        return state;
    }

    // Method Description:
    // - This is the method that App will call when the titlebar
    //   has been clicked. It dismisses any open flyouts.
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::TitlebarClicked()
    {
        if (_newTabButton && _newTabButton.Flyout())
        {
            _newTabButton.Flyout().Hide();
        }
        _DismissTabContextMenus();
    }

    // Method Description:
    // - Notifies all attached console controls that the visibility of the
    //   hosting window has changed. The underlying PTYs may need to know this
    //   for the proper response to `::GetConsoleWindow()` from a Win32 console app.
    // Arguments:
    // - showOrHide: Show is true; hide is false.
    // Return Value:
    // - <none>
    void TerminalPage::WindowVisibilityChanged(const bool showOrHide)
    {
        _visible = showOrHide;
        for (const auto& tab : _tabs)
        {
            if (auto tabImpl{ _GetTabImpl(tab) })
            {
                // Manually enumerate the panes in each tab; this will let us recycle TerminalSettings
                // objects but only have to iterate one time.
                tabImpl->GetRootPane()->WalkTree([&](auto&& pane) {
                    if (auto control = pane->GetTerminalControl())
                    {
                        control.WindowVisibilityChanged(showOrHide);
                    }
                });
            }
        }
    }

    // Method Description:
    // - Called when the user tries to do a search using keybindings.
    //   This will tell the active terminal control of the passed tab
    //   to create a search box and enable find process.
    // Arguments:
    // - tab: the tab where the search box should be created
    // Return Value:
    // - <none>
    void TerminalPage::_Find(const Tab& tab)
    {
        if (const auto& control{ tab.GetActiveTerminalControl() })
        {
            control.CreateSearchBoxControl();
        }
    }

    // Method Description:
    // - Toggles borderless mode. Hides the tab row, and raises our
    //   FocusModeChanged event.
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::ToggleFocusMode()
    {
        SetFocusMode(!_isInFocusMode);
    }

    void TerminalPage::SetFocusMode(const bool inFocusMode)
    {
        const auto newInFocusMode = inFocusMode;
        if (newInFocusMode != FocusMode())
        {
            _isInFocusMode = newInFocusMode;
            _UpdateTabView();
            FocusModeChanged.raise(*this, nullptr);
        }
    }

    // Method Description:
    // - Toggles fullscreen mode. Hides the tab row, and raises our
    //   FullscreenChanged event.
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::ToggleFullscreen()
    {
        SetFullscreen(!_isFullscreen);
    }

    // Method Description:
    // - Toggles always on top mode. Raises our AlwaysOnTopChanged event.
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::ToggleAlwaysOnTop()
    {
        _isAlwaysOnTop = !_isAlwaysOnTop;
        AlwaysOnTopChanged.raise(*this, nullptr);
    }

    // Method Description:
    // - Sets the tab split button color when a new tab color is selected
    // Arguments:
    // - color: The color of the newly selected tab, used to properly calculate
    //          the foreground color of the split button (to match the font
    //          color of the tab)
    // - accentColor: the actual color we are going to use to paint the tab row and
    //                split button, so that there is some contrast between the tab
    //                and the non-client are behind it
    // Return Value:
    // - <none>
    void TerminalPage::_SetNewTabButtonColor(const til::color color, const til::color accentColor)
    {
        constexpr auto lightnessThreshold = 0.6f;
        // TODO GH#3327: Look at what to do with the tab button when we have XAML theming
        const auto isBrightColor = ColorFix::GetLightness(color) >= lightnessThreshold;
        const auto isLightAccentColor = ColorFix::GetLightness(accentColor) >= lightnessThreshold;
        const auto hoverColorAdjustment = isLightAccentColor ? -0.05f : 0.05f;
        const auto pressedColorAdjustment = isLightAccentColor ? -0.1f : 0.1f;

        const auto foregroundColor = isBrightColor ? Colors::Black() : Colors::White();
        const auto hoverColor = til::color{ ColorFix::AdjustLightness(accentColor, hoverColorAdjustment) };
        const auto pressedColor = til::color{ ColorFix::AdjustLightness(accentColor, pressedColorAdjustment) };

        Media::SolidColorBrush backgroundBrush{ accentColor };
        Media::SolidColorBrush backgroundHoverBrush{ hoverColor };
        Media::SolidColorBrush backgroundPressedBrush{ pressedColor };
        Media::SolidColorBrush foregroundBrush{ foregroundColor };

        _newTabButton.Resources().Insert(winrt::box_value(L"SplitButtonBackground"), backgroundBrush);
        _newTabButton.Resources().Insert(winrt::box_value(L"SplitButtonBackgroundPointerOver"), backgroundHoverBrush);
        _newTabButton.Resources().Insert(winrt::box_value(L"SplitButtonBackgroundPressed"), backgroundPressedBrush);

        // Load bearing: The SplitButton uses SplitButtonForegroundSecondary for
        // the secondary button, but {TemplateBinding Foreground} for the
        // primary button.
        _newTabButton.Resources().Insert(winrt::box_value(L"SplitButtonForeground"), foregroundBrush);
        _newTabButton.Resources().Insert(winrt::box_value(L"SplitButtonForegroundPointerOver"), foregroundBrush);
        _newTabButton.Resources().Insert(winrt::box_value(L"SplitButtonForegroundPressed"), foregroundBrush);
        _newTabButton.Resources().Insert(winrt::box_value(L"SplitButtonForegroundSecondary"), foregroundBrush);
        _newTabButton.Resources().Insert(winrt::box_value(L"SplitButtonForegroundSecondaryPressed"), foregroundBrush);

        _newTabButton.Background(backgroundBrush);
        _newTabButton.Foreground(foregroundBrush);

        // This is just like what we do in Tab::_RefreshVisualState. We need
        // to manually toggle the visual state, so the setters in the visual
        // state group will re-apply, and set our currently selected colors in
        // the resources.
        VisualStateManager::GoToState(_newTabButton, L"FlyoutOpen", true);
        VisualStateManager::GoToState(_newTabButton, L"Normal", true);
    }

    // Method Description:
    // - Clears the tab split button color to a system color
    //   (or white if none is found) when the tab's color is cleared
    // - Clears the tab row color to a system color
    //   (or white if none is found) when the tab's color is cleared
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::_ClearNewTabButtonColor()
    {
        // TODO GH#3327: Look at what to do with the tab button when we have XAML theming
        winrt::hstring keys[] = {
            L"SplitButtonBackground",
            L"SplitButtonBackgroundPointerOver",
            L"SplitButtonBackgroundPressed",
            L"SplitButtonForeground",
            L"SplitButtonForegroundSecondary",
            L"SplitButtonForegroundPointerOver",
            L"SplitButtonForegroundPressed",
            L"SplitButtonForegroundSecondaryPressed"
        };

        // simply clear any of the colors in the split button's dict
        for (auto keyString : keys)
        {
            auto key = winrt::box_value(keyString);
            if (_newTabButton.Resources().HasKey(key))
            {
                _newTabButton.Resources().Remove(key);
            }
        }

        const auto res = Application::Current().Resources();

        const auto defaultBackgroundKey = winrt::box_value(L"TabViewItemHeaderBackground");
        const auto defaultForegroundKey = winrt::box_value(L"SystemControlForegroundBaseHighBrush");
        winrt::Windows::UI::Xaml::Media::SolidColorBrush backgroundBrush;
        winrt::Windows::UI::Xaml::Media::SolidColorBrush foregroundBrush;

        // TODO: Related to GH#3917 - I think if the system is set to "Dark"
        // theme, but the app is set to light theme, then this lookup still
        // returns to us the dark theme brushes. There's gotta be a way to get
        // the right brushes...
        // See also GH#5741
        if (res.HasKey(defaultBackgroundKey))
        {
            auto obj = res.Lookup(defaultBackgroundKey);
            backgroundBrush = obj.try_as<winrt::Windows::UI::Xaml::Media::SolidColorBrush>();
        }
        else
        {
            backgroundBrush = winrt::Windows::UI::Xaml::Media::SolidColorBrush{ winrt::Windows::UI::Colors::Black() };
        }

        if (res.HasKey(defaultForegroundKey))
        {
            auto obj = res.Lookup(defaultForegroundKey);
            foregroundBrush = obj.try_as<winrt::Windows::UI::Xaml::Media::SolidColorBrush>();
        }
        else
        {
            foregroundBrush = winrt::Windows::UI::Xaml::Media::SolidColorBrush{ winrt::Windows::UI::Colors::White() };
        }

        _newTabButton.Background(backgroundBrush);
        _newTabButton.Foreground(foregroundBrush);
    }

    // Function Description:
    // - This is a helper method to get the commandline out of a
    //   ExecuteCommandline action, break it into subcommands, and attempt to
    //   parse it into actions. This is used by _HandleExecuteCommandline for
    //   processing commandlines in the current WT window.
    // Arguments:
    // - args: the ExecuteCommandlineArgs to synthesize a list of startup actions for.
    // Return Value:
    // - an empty list if we failed to parse; otherwise, a list of actions to execute.
    std::vector<ActionAndArgs> TerminalPage::ConvertExecuteCommandlineToActions(const ExecuteCommandlineArgs& args)
    {
        ::TerminalApp::AppCommandlineArgs appArgs;
        if (appArgs.ParseArgs(args) == 0)
        {
            return appArgs.GetStartupActions();
        }

        return {};
    }

    void TerminalPage::_FocusActiveControl(IInspectable /*sender*/,
                                           IInspectable /*eventArgs*/)
    {
        _FocusCurrentTab(false);
    }

    bool TerminalPage::FocusMode() const
    {
        return _isInFocusMode;
    }

    bool TerminalPage::Fullscreen() const
    {
        return _isFullscreen;
    }

    // Method Description:
    // - Returns true if we're currently in "Always on top" mode. When we're in
    //   always on top mode, the window should be on top of all other windows.
    //   If multiple windows are all "always on top", they'll maintain their own
    //   z-order, with all the windows on top of all other non-topmost windows.
    // Arguments:
    // - <none>
    // Return Value:
    // - true if we should be in "always on top" mode
    bool TerminalPage::AlwaysOnTop() const
    {
        return _isAlwaysOnTop;
    }

    // Method Description:
    // - Returns true if the tab row should be visible when we're in full screen
    //   state.
    // Arguments:
    // - <none>
    // Return Value:
    // - true if the tab row should be visible in full screen state
    bool TerminalPage::ShowTabsFullscreen() const
    {
        return _showTabsFullscreen;
    }

    // Method Description:
    // - Updates the visibility of the tab row when in fullscreen state.
    void TerminalPage::SetShowTabsFullscreen(bool newShowTabsFullscreen)
    {
        if (_showTabsFullscreen == newShowTabsFullscreen)
        {
            return;
        }

        _showTabsFullscreen = newShowTabsFullscreen;

        // if we're currently in fullscreen, update tab view to make
        // sure tabs are given the correct visibility
        if (_isFullscreen)
        {
            _UpdateTabView();
        }
    }

    void TerminalPage::SetFullscreen(bool newFullscreen)
    {
        if (_isFullscreen == newFullscreen)
        {
            return;
        }
        _isFullscreen = newFullscreen;
        _UpdateTabView();
        FullscreenChanged.raise(*this, nullptr);
    }

    // Method Description:
    // - Updates the page's state for isMaximized when the window changes externally.
    void TerminalPage::Maximized(bool newMaximized)
    {
        _isMaximized = newMaximized;
    }

    // Method Description:
    // - Asks the window to change its maximized state.
    void TerminalPage::RequestSetMaximized(bool newMaximized)
    {
        if (_isMaximized == newMaximized)
        {
            return;
        }
        _isMaximized = newMaximized;
        ChangeMaximizeRequested.raise(*this, nullptr);
    }

    TerminalApp::IPaneContent TerminalPage::_makeSettingsContent()
    {
        if (auto app{ winrt::Windows::UI::Xaml::Application::Current().try_as<winrt::TerminalApp::App>() })
        {
            if (auto appPrivate{ winrt::get_self<implementation::App>(app) })
            {
                // Lazily load the Settings UI components so that we don't do it on startup.
                appPrivate->PrepareForSettingsUI();
            }
        }

        // Create the SUI pane content
        auto settingsContent{ winrt::make_self<SettingsPaneContent>(_settings) };
        auto sui = settingsContent->SettingsUI();

        if (_hostingHwnd)
        {
            sui.SetHostingWindow(reinterpret_cast<uint64_t>(*_hostingHwnd));
        }

        // GH#8767 - let unhandled keys in the SUI try to run commands too.
        sui.KeyDown({ get_weak(), &TerminalPage::_KeyDownHandler });

        sui.OpenJson([weakThis{ get_weak() }](auto&& /*s*/, winrt::Microsoft::Terminal::Settings::Model::SettingsTarget e) {
            if (auto page{ weakThis.get() })
            {
                page->_LaunchSettings(e);
            }
        });

        sui.ShowLoadWarningsDialog([weakThis{ get_weak() }](auto&& /*s*/, const Windows::Foundation::Collections::IVectorView<winrt::Microsoft::Terminal::Settings::Model::SettingsLoadWarnings>& warnings) {
            if (auto page{ weakThis.get() })
            {
                page->ShowLoadWarningsDialog.raise(*page, warnings);
            }
        });

        return *settingsContent;
    }

    // Method Description:
    // - Creates a settings UI tab and focuses it. If there's already a settings UI tab open,
    //   just focus the existing one.
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::OpenSettingsUI()
    {
        // If we're holding the settings tab's switch command, don't create a new one, switch to the existing one.
        if (!_settingsTab)
        {
            // Create the tab
            auto resultPane = std::make_shared<Pane>(_makeSettingsContent());
            _settingsTab = _CreateNewTabFromPane(resultPane);
        }
        else
        {
            _tabView.SelectedItem(_settingsTab.TabViewItem());
        }
    }

    // Method Description:
    // - Returns a com_ptr to the implementation type of the given tab if it's a Tab.
    //   If the tab is not a TerminalTab, returns nullptr.
    // Arguments:
    // - tab: the projected type of a Tab
    // Return Value:
    // - If the tab is a TerminalTab, a com_ptr to the implementation type.
    //   If the tab is not a TerminalTab, nullptr
    winrt::com_ptr<Tab> TerminalPage::_GetTabImpl(const TerminalApp::Tab& tab)
    {
        winrt::com_ptr<Tab> tabImpl;
        tabImpl.copy_from(winrt::get_self<Tab>(tab));
        return tabImpl;
    }

    // Method Description:
    // - Computes the delta for scrolling the tab's viewport.
    // Arguments:
    // - scrollDirection - direction (up / down) to scroll
    // - rowsToScroll - the number of rows to scroll
    // Return Value:
    // - delta - Signed delta, where a negative value means scrolling up.
    int TerminalPage::_ComputeScrollDelta(ScrollDirection scrollDirection, const uint32_t rowsToScroll)
    {
        return scrollDirection == ScrollUp ? -1 * rowsToScroll : rowsToScroll;
    }

    // Method Description:
    // - Reads system settings for scrolling (based on the step of the mouse scroll).
    // Upon failure fallbacks to default.
    // Return Value:
    // - The number of rows to scroll or a magic value of WHEEL_PAGESCROLL
    // indicating that we need to scroll an entire view height
    uint32_t TerminalPage::_ReadSystemRowsToScroll()
    {
        uint32_t systemRowsToScroll;
        if (!SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &systemRowsToScroll, 0))
        {
            LOG_LAST_ERROR();

            // If SystemParametersInfoW fails, which it shouldn't, fall back to
            // Windows' default value.
            return DefaultRowsToScroll;
        }

        return systemRowsToScroll;
    }

    // Method Description:
    // - Displays a dialog stating the "Touch Keyboard and Handwriting Panel
    //   Service" is disabled.
    void TerminalPage::ShowKeyboardServiceWarning() const
    {
        if (!_IsMessageDismissed(InfoBarMessage::KeyboardServiceWarning))
        {
            if (const auto keyboardServiceWarningInfoBar = FindName(L"KeyboardServiceWarningInfoBar").try_as<MUX::Controls::InfoBar>())
            {
                keyboardServiceWarningInfoBar.IsOpen(true);
            }
        }
    }

    // Function Description:
    // - Helper function to get the OS-localized name for the "Touch Keyboard
    //   and Handwriting Panel Service". If we can't open up the service for any
    //   reason, then we'll just return the service's key, "TabletInputService".
    // Return Value:
    // - The OS-localized name for the TabletInputService
    winrt::hstring _getTabletServiceName()
    {
        wil::unique_schandle hManager{ OpenSCManagerW(nullptr, nullptr, 0) };

        if (LOG_LAST_ERROR_IF(!hManager.is_valid()))
        {
            return winrt::hstring{ TabletInputServiceKey };
        }

        DWORD cchBuffer = 0;
        const auto ok = GetServiceDisplayNameW(hManager.get(), TabletInputServiceKey.data(), nullptr, &cchBuffer);

        // Windows 11 doesn't have a TabletInputService.
        // (It was renamed to TextInputManagementService, because people kept thinking that a
        // service called "tablet-something" is system-irrelevant on PCs and can be disabled.)
        if (ok || GetLastError() != ERROR_INSUFFICIENT_BUFFER)
        {
            return winrt::hstring{ TabletInputServiceKey };
        }

        std::wstring buffer;
        cchBuffer += 1; // Add space for a null
        buffer.resize(cchBuffer);

        if (LOG_LAST_ERROR_IF(!GetServiceDisplayNameW(hManager.get(),
                                                      TabletInputServiceKey.data(),
                                                      buffer.data(),
                                                      &cchBuffer)))
        {
            return winrt::hstring{ TabletInputServiceKey };
        }
        return winrt::hstring{ buffer };
    }

    // Method Description:
    // - Return the fully-formed warning message for the
    //   "KeyboardServiceDisabled" InfoBar. This InfoBar is used to warn the user
    //   if the keyboard service is disabled, and uses the OS localization for
    //   the service's actual name. It's bound to the bar in XAML.
    // Return Value:
    // - The warning message, including the OS-localized service name.
    winrt::hstring TerminalPage::KeyboardServiceDisabledText()
    {
        const auto serviceName{ _getTabletServiceName() };
        const auto text{ RS_fmt(L"KeyboardServiceWarningText", serviceName) };
        return winrt::hstring{ text };
    }

    // Method Description:
    // - Update the RequestedTheme of the specified FrameworkElement and all its
    //   Parent elements. We need to do this so that we can actually theme all
    //   of the elements of the TeachingTip. See GH#9717
    // Arguments:
    // - element: The TeachingTip to set the theme on.
    // Return Value:
    // - <none>
    void TerminalPage::_UpdateTeachingTipTheme(winrt::Windows::UI::Xaml::FrameworkElement element)
    {
        auto theme{ _settings.GlobalSettings().CurrentTheme() };
        auto requestedTheme{ theme.RequestedTheme() };
        while (element)
        {
            element.RequestedTheme(requestedTheme);
            element = element.Parent().try_as<winrt::Windows::UI::Xaml::FrameworkElement>();
        }
    }

    // Method Description:
    // - Display the name and ID of this window in a TeachingTip. If the window
    //   has no name, the name will be presented as "<unnamed-window>".
    // - This can be invoked by either:
    //   * An identifyWindow action, that displays the info only for the current
    //     window
    //   * An identifyWindows action, that displays the info for all windows.
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::IdentifyWindow()
    {
        // If we haven't ever loaded the TeachingTip, then do so now and
        // create the toast for it.
        if (_windowIdToast == nullptr)
        {
            if (auto tip{ FindName(L"WindowIdToast").try_as<MUX::Controls::TeachingTip>() })
            {
                _windowIdToast = std::make_shared<Toast>(tip);
                // IsLightDismissEnabled == true is bugged and poorly interacts with multi-windowing.
                // It causes the tip to be immediately dismissed when another tip is opened in another window.
                tip.IsLightDismissEnabled(false);
                // Make sure to use the weak ref when setting up this callback.
                tip.Closed({ get_weak(), &TerminalPage::_FocusActiveControl });
            }
        }
        _UpdateTeachingTipTheme(WindowIdToast().try_as<winrt::Windows::UI::Xaml::FrameworkElement>());

        if (_windowIdToast != nullptr)
        {
            _windowIdToast->Open();
        }
    }

    void TerminalPage::ShowTerminalWorkingDirectory()
    {
        // If we haven't ever loaded the TeachingTip, then do so now and
        // create the toast for it.
        if (_windowCwdToast == nullptr)
        {
            if (auto tip{ FindName(L"WindowCwdToast").try_as<MUX::Controls::TeachingTip>() })
            {
                _windowCwdToast = std::make_shared<Toast>(tip);
                // Make sure to use the weak ref when setting up this
                // callback.
                tip.Closed({ get_weak(), &TerminalPage::_FocusActiveControl });
            }
        }
        _UpdateTeachingTipTheme(WindowCwdToast().try_as<winrt::Windows::UI::Xaml::FrameworkElement>());

        if (_windowCwdToast != nullptr)
        {
            _windowCwdToast->Open();
        }
    }

    // Method Description:
    // - Called when the user hits the "Ok" button on the WindowRenamer TeachingTip.
    // - Will raise an event that will bubble up to the monarch, asking if this
    //   name is acceptable.
    //   - we'll eventually get called back in TerminalPage::WindowName(hstring).
    // Arguments:
    // - <unused>
    // Return Value:
    // - <none>
    void TerminalPage::_WindowRenamerActionClick(const IInspectable& /*sender*/,
                                                 const IInspectable& /*eventArgs*/)
    {
        auto newName = WindowRenamerTextBox().Text();
        _RequestWindowRename(newName);
    }

    void TerminalPage::_RequestWindowRename(const winrt::hstring& newName)
    {
        auto request = winrt::make<implementation::RenameWindowRequestedArgs>(newName);
        // The WindowRenamer is _not_ a Toast - we want it to stay open until
        // the user dismisses it.
        if (WindowRenamer())
        {
            WindowRenamer().IsOpen(false);
        }
        RenameWindowRequested.raise(*this, request);
        // We can't just use request.Successful here, because the handler might
        // (will) be handling this asynchronously, so when control returns to
        // us, this hasn't actually been handled yet. We'll get called back in
        // RenameFailed if this fails.
        //
        // Theoretically we could do a IAsyncOperation<RenameWindowResult> kind
        // of thing with co_return winrt::make<RenameWindowResult>(false).
    }

    // Method Description:
    // - Used to track if the user pressed enter with the renamer open. If we
    //   immediately focus it after hitting Enter on the command palette, then
    //   the Enter keydown will dismiss the command palette and open the
    //   renamer, and then the enter keyup will go to the renamer. So we need to
    //   make sure both a down and up go to the renamer.
    // Arguments:
    // - e: the KeyRoutedEventArgs describing the key that was released
    // Return Value:
    // - <none>
    void TerminalPage::_WindowRenamerKeyDown(const IInspectable& /*sender*/,
                                             const winrt::Windows::UI::Xaml::Input::KeyRoutedEventArgs& e)
    {
        const auto key = e.OriginalKey();
        if (key == Windows::System::VirtualKey::Enter)
        {
            _renamerPressedEnter = true;
        }
    }

    // Method Description:
    // - Manually handle Enter and Escape for committing and dismissing a window
    //   rename. This is highly similar to the TabHeaderControl's KeyUp handler.
    // Arguments:
    // - e: the KeyRoutedEventArgs describing the key that was released
    // Return Value:
    // - <none>
    void TerminalPage::_WindowRenamerKeyUp(const IInspectable& sender,
                                           const winrt::Windows::UI::Xaml::Input::KeyRoutedEventArgs& e)
    {
        const auto key = e.OriginalKey();
        if (key == Windows::System::VirtualKey::Enter && _renamerPressedEnter)
        {
            // User is done making changes, close the rename box
            _WindowRenamerActionClick(sender, nullptr);
        }
        else if (key == Windows::System::VirtualKey::Escape)
        {
            // User wants to discard the changes they made
            WindowRenamerTextBox().Text(_WindowProperties.WindowName());
            WindowRenamer().IsOpen(false);
            _renamerPressedEnter = false;
        }
    }

    // Method Description:
    // - This function stops people from duplicating the base profile, because
    //   it gets ~ ~ weird ~ ~ when they do. Remove when TODO GH#5047 is done.
    Profile TerminalPage::GetClosestProfileForDuplicationOfProfile(const Profile& profile) const noexcept
    {
        if (profile == _settings.ProfileDefaults())
        {
            return _settings.FindProfile(_settings.GlobalSettings().DefaultProfile());
        }
        return profile;
    }

    // Function Description:
    // - Helper to launch a new WT instance elevated. It'll do this by spawning
    //   a helper process, who will asking the shell to elevate the process for
    //   us. This might cause a UAC prompt. The elevation is performed on a
    //   background thread, as to not block the UI thread.
    // Arguments:
    // - newTerminalArgs: A NewTerminalArgs describing the terminal instance
    //   that should be spawned. The Profile should be filled in with the GUID
    //   of the profile we want to launch.
    // Return Value:
    // - <none>
    // Important: Don't take the param by reference, since we'll be doing work
    // on another thread.
    void TerminalPage::_OpenElevatedWT(NewTerminalArgs newTerminalArgs)
    {
        // BODGY
        //
        // We're going to construct the commandline we want, then toss it to a
        // helper process called `elevate-shim.exe` that happens to live next to
        // us. elevate-shim.exe will be the one to call ShellExecute with the
        // args that we want (to elevate the given profile).
        //
        // We can't be the one to call ShellExecute ourselves. ShellExecute
        // requires that the calling process stays alive until the child is
        // spawned. However, in the case of something like `wt -p
        // AlwaysElevateMe`, then the original WT will try to ShellExecute a new
        // wt.exe (elevated) and immediately exit, preventing ShellExecute from
        // successfully spawning the elevated WT.

        std::filesystem::path exePath = wil::GetModuleFileNameW<std::wstring>(nullptr);
        exePath.replace_filename(L"elevate-shim.exe");

        // Build the commandline to pass to wt for this set of NewTerminalArgs
        auto cmdline{
            fmt::format(FMT_COMPILE(L"new-tab {}"), newTerminalArgs.ToCommandline())
        };

        wil::unique_process_information pi;
        STARTUPINFOW si{};
        si.cb = sizeof(si);

        LOG_IF_WIN32_BOOL_FALSE(CreateProcessW(exePath.c_str(),
                                               cmdline.data(),
                                               nullptr,
                                               nullptr,
                                               FALSE,
                                               0,
                                               nullptr,
                                               nullptr,
                                               &si,
                                               &pi));

        // TODO: GH#8592 - It may be useful to pop a Toast here in the original
        // Terminal window informing the user that the tab was opened in a new
        // window.
    }

    // Method Description:
    // - If the requested settings want us to elevate this new terminal
    //   instance, and we're not currently elevated, then open the new terminal
    //   as an elevated instance (using _OpenElevatedWT). Does nothing if we're
    //   already elevated, or if the control settings don't want to be elevated.
    // Arguments:
    // - newTerminalArgs: The NewTerminalArgs for this terminal instance
    // - controlSettings: The constructed TerminalSettingsCreateResult for this Terminal instance
    // - profile: The Profile we're using to launch this Terminal instance
    // Return Value:
    // - true iff we tossed this request to an elevated window. Callers can use
    //   this result to early-return if needed.
    bool TerminalPage::_maybeElevate(const NewTerminalArgs& newTerminalArgs,
                                     const Settings::TerminalSettingsCreateResult& controlSettings,
                                     const Profile& profile)
    {
        // When duplicating a tab there aren't any newTerminalArgs.
        if (!newTerminalArgs)
        {
            return false;
        }

        const auto defaultSettings = controlSettings.DefaultSettings();

        // If we don't even want to elevate we can return early.
        // If we're already elevated we can also return, because it doesn't get any more elevated than that.
        if (!defaultSettings->Elevate() || IsRunningElevated())
        {
            return false;
        }

        // Manually set the Profile of the NewTerminalArgs to the guid we've
        // resolved to. If there was a profile in the NewTerminalArgs, this
        // will be that profile's GUID. If there wasn't, then we'll use
        // whatever the default profile's GUID is.
        newTerminalArgs.Profile(::Microsoft::Console::Utils::GuidToString(profile.Guid()));
        newTerminalArgs.StartingDirectory(_evaluatePathForCwd(defaultSettings->StartingDirectory()));
        _OpenElevatedWT(newTerminalArgs);
        return true;
    }

    // Method Description:
    // - Handles the change of connection state.
    // If the connection state is failure show information bar suggesting to configure termination behavior
    // (unless user asked not to show this message again)
    // Arguments:
    // - sender: the ICoreState instance containing the connection state
    // Return Value:
    // - <none>
    safe_void_coroutine TerminalPage::_ConnectionStateChangedHandler(const IInspectable& sender, const IInspectable& /*args*/)
    {
        if (const auto coreState{ sender.try_as<winrt::Microsoft::Terminal::Control::ICoreState>() })
        {
            const auto newConnectionState = coreState.ConnectionState();
            const auto weak = get_weak();
            co_await wil::resume_foreground(Dispatcher());
            const auto strong = weak.get();
            if (!strong)
            {
                co_return;
            }

            _adjustProcessPriorityThrottled->Run();

            if (newConnectionState == ConnectionState::Failed && !_IsMessageDismissed(InfoBarMessage::CloseOnExitInfo))
            {
                if (const auto infoBar = FindName(L"CloseOnExitInfoBar").try_as<MUX::Controls::InfoBar>())
                {
                    infoBar.IsOpen(true);
                }
            }
        }
    }

    // Method Description:
    // - Persists the user's choice not to show information bar guiding to configure termination behavior.
    // Then hides this information buffer.
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::_CloseOnExitInfoDismissHandler(const IInspectable& /*sender*/, const IInspectable& /*args*/) const
    {
        _DismissMessage(InfoBarMessage::CloseOnExitInfo);
        if (const auto infoBar = FindName(L"CloseOnExitInfoBar").try_as<MUX::Controls::InfoBar>())
        {
            infoBar.IsOpen(false);
        }
    }

    // Method Description:
    // - Persists the user's choice not to show information bar warning about "Touch keyboard and Handwriting Panel Service" disabled
    // Then hides this information buffer.
    // Arguments:
    // - <none>
    // Return Value:
    // - <none>
    void TerminalPage::_KeyboardServiceWarningInfoDismissHandler(const IInspectable& /*sender*/, const IInspectable& /*args*/) const
    {
        _DismissMessage(InfoBarMessage::KeyboardServiceWarning);
        if (const auto infoBar = FindName(L"KeyboardServiceWarningInfoBar").try_as<MUX::Controls::InfoBar>())
        {
            infoBar.IsOpen(false);
        }
    }

    // Method Description:
    // - Checks whether information bar message was dismissed earlier (in the application state)
    // Arguments:
    // - message: message to look for in the state
    // Return Value:
    // - true, if the message was dismissed
    bool TerminalPage::_IsMessageDismissed(const InfoBarMessage& message)
    {
        if (const auto dismissedMessages{ ApplicationState::SharedInstance().DismissedMessages() })
        {
            for (const auto& dismissedMessage : dismissedMessages)
            {
                if (dismissedMessage == message)
                {
                    return true;
                }
            }
        }
        return false;
    }

    // Method Description:
    // - Persists the user's choice to dismiss information bar message (in application state)
    // Arguments:
    // - message: message to dismiss
    // Return Value:
    // - <none>
    void TerminalPage::_DismissMessage(const InfoBarMessage& message)
    {
        const auto applicationState = ApplicationState::SharedInstance();
        std::vector<InfoBarMessage> messages;

        if (const auto values = applicationState.DismissedMessages())
        {
            messages.resize(values.Size());
            values.GetMany(0, messages);
        }

        if (std::none_of(messages.begin(), messages.end(), [&](const auto& m) { return m == message; }))
        {
            messages.emplace_back(message);
        }

        applicationState.DismissedMessages(std::move(messages));
    }

    void TerminalPage::_updateThemeColors()
    {
        if (_settings == nullptr)
        {
            return;
        }

        const auto theme = _settings.GlobalSettings().CurrentTheme();
        auto requestedTheme{ theme.RequestedTheme() };

        {
            _updatePaneResources(requestedTheme);

            for (const auto& tab : _tabs)
            {
                if (auto tabImpl{ _GetTabImpl(tab) })
                {
                    // The root pane will propagate the theme change to all its children.
                    if (const auto& rootPane{ tabImpl->GetRootPane() })
                    {
                        rootPane->UpdateResources(_paneResources);
                    }
                }
            }
        }

        const auto res = Application::Current().Resources();

        // Use our helper to lookup the theme-aware version of the resource.
        const auto tabViewBackgroundKey = winrt::box_value(L"TabViewBackground");
        const auto backgroundSolidBrush = ThemeLookup(res, requestedTheme, tabViewBackgroundKey).as<Media::SolidColorBrush>();

        til::color bgColor = backgroundSolidBrush.Color();

        Media::Brush terminalBrush{ nullptr };
        if (const auto tab{ _GetFocusedTabImpl() })
        {
            if (const auto& pane{ tab->GetActivePane() })
            {
                if (const auto& lastContent{ pane->GetLastFocusedContent() })
                {
                    terminalBrush = lastContent.BackgroundBrush();
                }
            }
        }

        // GH#19604: Get the theme's tabRow color to use as the acrylic tint.
        const auto tabRowBg{ theme.TabRow() ? (_activated ? theme.TabRow().Background() :
                                                            theme.TabRow().UnfocusedBackground()) :
                                              ThemeColor{ nullptr } };

        if (_settings.GlobalSettings().UseAcrylicInTabRow() && (_activated || _settings.GlobalSettings().EnableUnfocusedAcrylic()))
        {
            if (tabRowBg)
            {
                bgColor = ThemeColor::ColorFromBrush(tabRowBg.Evaluate(res, terminalBrush, true));
            }

            const auto acrylicBrush = Media::AcrylicBrush();
            acrylicBrush.BackgroundSource(Media::AcrylicBackgroundSource::HostBackdrop);
            acrylicBrush.FallbackColor(bgColor);
            acrylicBrush.TintColor(bgColor);
            acrylicBrush.TintOpacity(0.5);

            TitlebarBrush(acrylicBrush);
        }
        else if (tabRowBg)
        {
            const auto themeBrush{ tabRowBg.Evaluate(res, terminalBrush, true) };
            bgColor = ThemeColor::ColorFromBrush(themeBrush);
            // If the tab content returned nullptr for the terminalBrush, we
            // _don't_ want to use it as the tab row background. We want to just
            // use the default tab row background.
            TitlebarBrush(themeBrush ? themeBrush : backgroundSolidBrush);
        }
        else
        {
            // Nothing was set in the theme - fall back to our original `TabViewBackground` color.
            TitlebarBrush(backgroundSolidBrush);
        }

        if (!_settings.GlobalSettings().ShowTabsInTitlebar())
        {
            _tabRow.Background(TitlebarBrush());
        }

        // Second: Update the colors of our individual TabViewItems. This
        // applies tab.background to the tabs via Tab::ThemeColor.
        //
        // Do this second, so that we already know the bgColor of the titlebar.
        {
            const auto tabBackground = theme.Tab() ? theme.Tab().Background() : nullptr;
            const auto tabUnfocusedBackground = theme.Tab() ? theme.Tab().UnfocusedBackground() : nullptr;
            for (const auto& tab : _tabs)
            {
                winrt::com_ptr<Tab> tabImpl;
                tabImpl.copy_from(winrt::get_self<Tab>(tab));
                tabImpl->ThemeColor(tabBackground, tabUnfocusedBackground, bgColor);
            }
        }
        // Update the new tab button to have better contrast with the new color.
        // In theory, it would be convenient to also change these for the
        // inactive tabs as well, but we're leaving that as a follow up.
        _SetNewTabButtonColor(bgColor, bgColor);

        // Third: the window frame. This is basically the same logic as the tab row background.
        // We'll set our `FrameBrush` property, for the window to later use.
        const auto windowTheme{ theme.Window() };
        if (auto windowFrame{ windowTheme ? (_activated ? windowTheme.Frame() :
                                                          windowTheme.UnfocusedFrame()) :
                                            ThemeColor{ nullptr } })
        {
            const auto themeBrush{ windowFrame.Evaluate(res, terminalBrush, true) };
            FrameBrush(themeBrush);
        }
        else
        {
            // Nothing was set in the theme - fall back to null. The window will
            // use that as an indication to use the default window frame.
            FrameBrush(nullptr);
        }
    }

    // Function Description:
    // - Attempts to load some XAML resources that Panes will need. This includes:
    //   * The Color they'll use for active Panes's borders - SystemAccentColor
    //   * The Brush they'll use for inactive Panes - TabViewBackground (to match the
    //     color of the titlebar)
    // Arguments:
    // - requestedTheme: this should be the currently active Theme for the app
    // Return Value:
    // - <none>
    void TerminalPage::_updatePaneResources(const winrt::Windows::UI::Xaml::ElementTheme& requestedTheme)
    {
        const auto res = Application::Current().Resources();
        const auto accentColorKey = winrt::box_value(L"SystemAccentColor");
        if (res.HasKey(accentColorKey))
        {
            const auto colorFromResources = ThemeLookup(res, requestedTheme, accentColorKey);
            // If SystemAccentColor is _not_ a Color for some reason, use
            // Transparent as the color, so we don't do this process again on
            // the next pane (by leaving s_focusedBorderBrush nullptr)
            auto actualColor = winrt::unbox_value_or<Color>(colorFromResources, Colors::Black());
            _paneResources.focusedBorderBrush = SolidColorBrush(actualColor);
        }
        else
        {
            // DON'T use Transparent here - if it's "Transparent", then it won't
            // be able to hittest for clicks, and then clicking on the border
            // will eat focus.
            _paneResources.focusedBorderBrush = SolidColorBrush{ Colors::Black() };
        }

        const auto unfocusedBorderBrushKey = winrt::box_value(L"UnfocusedBorderBrush");
        if (res.HasKey(unfocusedBorderBrushKey))
        {
            // MAKE SURE TO USE ThemeLookup, so that we get the correct resource for
            // the requestedTheme, not just the value from the resources (which
            // might not respect the settings' requested theme)
            auto obj = ThemeLookup(res, requestedTheme, unfocusedBorderBrushKey);
            _paneResources.unfocusedBorderBrush = obj.try_as<winrt::Windows::UI::Xaml::Media::SolidColorBrush>();
        }
        else
        {
            // DON'T use Transparent here - if it's "Transparent", then it won't
            // be able to hittest for clicks, and then clicking on the border
            // will eat focus.
            _paneResources.unfocusedBorderBrush = SolidColorBrush{ Colors::Black() };
        }

        const auto broadcastColorKey = winrt::box_value(L"BroadcastPaneBorderColor");
        if (res.HasKey(broadcastColorKey))
        {
            // MAKE SURE TO USE ThemeLookup
            auto obj = ThemeLookup(res, requestedTheme, broadcastColorKey);
            _paneResources.broadcastBorderBrush = obj.try_as<winrt::Windows::UI::Xaml::Media::SolidColorBrush>();
        }
        else
        {
            // DON'T use Transparent here - if it's "Transparent", then it won't
            // be able to hittest for clicks, and then clicking on the border
            // will eat focus.
            _paneResources.broadcastBorderBrush = SolidColorBrush{ Colors::Black() };
        }
    }

    void TerminalPage::_adjustProcessPriority() const
    {
        // Windowing is single-threaded, so this will not cause a race condition.
        static uint64_t s_lastUpdateHash{ 0 };
        static bool s_supported{ true };

        if (!s_supported || !_hostingHwnd.has_value())
        {
            return;
        }

        std::array<HANDLE, 32> processes;
        auto it = processes.begin();
        const auto end = processes.end();

        auto&& appendFromControl = [&](auto&& control) {
            if (it == end)
            {
                return;
            }
            if (control)
            {
                if (const auto conn{ control.Connection() })
                {
                    if (const auto pty{ conn.try_as<winrt::Microsoft::Terminal::TerminalConnection::ConptyConnection>() })
                    {
                        if (const uint64_t process{ pty.RootProcessHandle() }; process != 0)
                        {
                            *it++ = reinterpret_cast<HANDLE>(process);
                        }
                    }
                }
            }
        };

        auto&& appendFromTab = [&](auto&& tabImpl) {
            if (const auto pane{ tabImpl->GetRootPane() })
            {
                pane->WalkTree([&](auto&& child) {
                    if (const auto& control{ child->GetTerminalControl() })
                    {
                        appendFromControl(control);
                    }
                });
            }
        };

        if (!_activated)
        {
            // When a window is out of focus, we want to attach all of the processes
            // under it to the window so they all go into the background at the same time.
            for (auto&& tab : _tabs)
            {
                if (auto tabImpl{ _GetTabImpl(tab) })
                {
                    appendFromTab(tabImpl);
                }
            }
        }
        else
        {
            // When a window is in focus, propagate our foreground boost (if we have one)
            // to current all panes in the current tab.
            if (auto tabImpl{ _GetFocusedTabImpl() })
            {
                appendFromTab(tabImpl);
            }
        }

        const auto count{ gsl::narrow_cast<DWORD>(it - processes.begin()) };
        const auto hash = til::hash((void*)processes.data(), count * sizeof(HANDLE));

        if (hash == s_lastUpdateHash)
        {
            return;
        }

        s_lastUpdateHash = hash;
        const auto hr = TerminalTrySetWindowAssociatedProcesses(_hostingHwnd.value(), count, count ? processes.data() : nullptr);

        if (S_FALSE == hr)
        {
            // Don't bother trying again or logging. The wrapper tells us it's unsupported.
            s_supported = false;
            return;
        }

        TraceLoggingWrite(
            g_hTerminalAppProvider,
            "CalledNewQoSAPI",
            TraceLoggingValue(reinterpret_cast<uintptr_t>(_hostingHwnd.value()), "hwnd"),
            TraceLoggingValue(count),
            TraceLoggingHResult(hr));
#ifdef _DEBUG
        OutputDebugStringW(fmt::format(FMT_COMPILE(L"Submitted {} processes to TerminalTrySetWindowAssociatedProcesses; return=0x{:08x}\n"), count, hr).c_str());
#endif
    }

    void TerminalPage::WindowActivated(const bool activated)
    {
        // Stash if we're activated. Use that when we reload
        // the settings, change active panes, etc.
        _activated = activated;
        _updateThemeColors();

        _adjustProcessPriorityThrottled->Run();

        if (const auto& tab{ _GetFocusedTabImpl() })
        {
            if (tab->TabStatus().IsInputBroadcastActive())
            {
                tab->GetRootPane()->WalkTree([activated](const auto& p) {
                    if (const auto& control{ p->GetTerminalControl() })
                    {
                        control.CursorVisibility(activated ?
                                                     Microsoft::Terminal::Control::CursorDisplayState::Shown :
                                                     Microsoft::Terminal::Control::CursorDisplayState::Default);
                    }
                });
            }
        }
    }

    safe_void_coroutine TerminalPage::_ControlCompletionsChangedHandler(const IInspectable sender,
                                                                        const CompletionsChangedEventArgs args)
    {
        // This won't even get hit if the velocity flag is disabled - we gate
        // registering for the event based off of
        // Feature_ShellCompletions::IsEnabled back in _RegisterTerminalEvents

        // User must explicitly opt-in on Preview builds
        if (!_settings.GlobalSettings().EnableShellCompletionMenu())
        {
            co_return;
        }

        // Parse the json string into a collection of actions
        try
        {
            auto commandsCollection = Command::ParsePowerShellMenuComplete(args.MenuJson(),
                                                                           args.ReplacementLength());

            auto weakThis{ get_weak() };
            Dispatcher().RunAsync(CoreDispatcherPriority::Normal, [weakThis, commandsCollection, sender]() {
                // On the UI thread...
                if (const auto& page{ weakThis.get() })
                {
                    // Open the Suggestions UI with the commands from the control
                    page->_OpenSuggestions(sender.try_as<TermControl>(), commandsCollection, SuggestionsMode::Menu, L"");
                }
            });
        }
        CATCH_LOG();
    }

    void TerminalPage::_OpenSuggestions(
        const TermControl& sender,
        IVector<Command> commandsCollection,
        winrt::TerminalApp::SuggestionsMode mode,
        winrt::hstring filterText)

    {
        // ON THE UI THREAD
        assert(Dispatcher().HasThreadAccess());

        if (commandsCollection == nullptr)
        {
            return;
        }
        if (commandsCollection.Size() == 0)
        {
            if (const auto p = SuggestionsElement())
            {
                p.Visibility(Visibility::Collapsed);
            }
            return;
        }

        const auto& control{ sender ? sender : _GetActiveControl() };
        if (!control)
        {
            return;
        }

        const auto& sxnUi{ LoadSuggestionsUI() };

        const auto characterSize{ control.CharacterDimensions() };
        // This is in control-relative space. We'll need to convert it to page-relative space.
        const auto cursorPos{ control.CursorPositionInDips() };
        const auto controlTransform = control.TransformToVisual(this->Root());
        const auto realCursorPos{ controlTransform.TransformPoint({ cursorPos.X, cursorPos.Y }) }; // == controlTransform + cursorPos
        const Windows::Foundation::Size windowDimensions{ gsl::narrow_cast<float>(ActualWidth()), gsl::narrow_cast<float>(ActualHeight()) };

        sxnUi.Open(mode,
                   commandsCollection,
                   filterText,
                   realCursorPos,
                   windowDimensions,
                   characterSize.Height);
    }

    void TerminalPage::_PopulateContextMenu(const TermControl& control,
                                            const MUX::Controls::CommandBarFlyout& menu,
                                            const bool withSelection)
    {
        // withSelection can be used to add actions that only appear if there's
        // selected text, like "search the web"

        if (!control || !menu)
        {
            return;
        }

        // Helper lambda for dispatching an ActionAndArgs onto the
        // ShortcutActionDispatch. Used below to wire up each menu entry to the
        // respective action.

        auto weak = get_weak();
        auto makeCallback = [weak](const ActionAndArgs& actionAndArgs) {
            return [weak, actionAndArgs](auto&&, auto&&) {
                if (auto page{ weak.get() })
                {
                    page->_actionDispatch->DoAction(actionAndArgs);
                }
            };
        };

        auto makeItem = [&makeCallback](const winrt::hstring& label,
                                        const winrt::hstring& icon,
                                        const auto& action,
                                        auto& targetMenu) {
            AppBarButton button{};

            if (!icon.empty())
            {
                auto iconElement = UI::IconPathConverter::IconWUX(icon);
                Automation::AutomationProperties::SetAccessibilityView(iconElement, Automation::Peers::AccessibilityView::Raw);
                button.Icon(iconElement);
            }

            button.Label(label);
            button.Click(makeCallback(action));
            targetMenu.SecondaryCommands().Append(button);
        };

        auto makeMenuItem = [](const winrt::hstring& label,
                               const winrt::hstring& icon,
                               const auto& subMenu,
                               auto& targetMenu) {
            AppBarButton button{};

            if (!icon.empty())
            {
                auto iconElement = UI::IconPathConverter::IconWUX(icon);
                Automation::AutomationProperties::SetAccessibilityView(iconElement, Automation::Peers::AccessibilityView::Raw);
                button.Icon(iconElement);
            }

            button.Label(label);
            button.Flyout(subMenu);
            targetMenu.SecondaryCommands().Append(button);
        };

        auto makeContextItem = [&makeCallback](const winrt::hstring& label,
                                               const winrt::hstring& icon,
                                               const winrt::hstring& tooltip,
                                               const auto& action,
                                               const auto& subMenu,
                                               auto& targetMenu) {
            AppBarButton button{};

            if (!icon.empty())
            {
                auto iconElement = UI::IconPathConverter::IconWUX(icon);
                Automation::AutomationProperties::SetAccessibilityView(iconElement, Automation::Peers::AccessibilityView::Raw);
                button.Icon(iconElement);
            }

            button.Label(label);
            button.Click(makeCallback(action));
            WUX::Controls::ToolTipService::SetToolTip(button, box_value(tooltip));
            button.ContextFlyout(subMenu);
            targetMenu.SecondaryCommands().Append(button);
        };

        const auto focusedProfile = _GetFocusedTabImpl()->GetFocusedProfile();
        auto separatorItem = AppBarSeparator{};
        auto activeProfiles = _settings.ActiveProfiles();
        auto activeProfileCount = gsl::narrow_cast<int>(activeProfiles.Size());
        MUX::Controls::CommandBarFlyout splitPaneMenu{};

        // Wire up each item to the action that should be performed. By actually
        // connecting these to actions, we ensure the implementation is
        // consistent. This also leaves room for customizing this menu with
        // actions in the future.

        makeItem(RS_(L"DuplicateTabText"), L"\xF5ED", ActionAndArgs{ ShortcutAction::DuplicateTab, nullptr }, menu);

        const auto focusedProfileName = focusedProfile.Name();
        const auto focusedProfileIcon = focusedProfile.Icon().Resolved();
        const auto splitPaneDuplicateText = RS_(L"SplitPaneDuplicateText") + L" " + focusedProfileName; // SplitPaneDuplicateText

        const auto splitPaneRightText = RS_(L"SplitPaneRightText");
        const auto splitPaneDownText = RS_(L"SplitPaneDownText");
        const auto splitPaneUpText = RS_(L"SplitPaneUpText");
        const auto splitPaneLeftText = RS_(L"SplitPaneLeftText");
        const auto splitPaneToolTipText = RS_(L"SplitPaneToolTipText");

        MUX::Controls::CommandBarFlyout splitPaneContextMenu{};
        makeItem(splitPaneRightText, focusedProfileIcon, ActionAndArgs{ ShortcutAction::SplitPane, SplitPaneArgs{ SplitType::Duplicate, SplitDirection::Right, .5, nullptr } }, splitPaneContextMenu);
        makeItem(splitPaneDownText, focusedProfileIcon, ActionAndArgs{ ShortcutAction::SplitPane, SplitPaneArgs{ SplitType::Duplicate, SplitDirection::Down, .5, nullptr } }, splitPaneContextMenu);
        makeItem(splitPaneUpText, focusedProfileIcon, ActionAndArgs{ ShortcutAction::SplitPane, SplitPaneArgs{ SplitType::Duplicate, SplitDirection::Up, .5, nullptr } }, splitPaneContextMenu);
        makeItem(splitPaneLeftText, focusedProfileIcon, ActionAndArgs{ ShortcutAction::SplitPane, SplitPaneArgs{ SplitType::Duplicate, SplitDirection::Left, .5, nullptr } }, splitPaneContextMenu);

        makeContextItem(splitPaneDuplicateText, focusedProfileIcon, splitPaneToolTipText, ActionAndArgs{ ShortcutAction::SplitPane, SplitPaneArgs{ SplitType::Duplicate, SplitDirection::Automatic, .5, nullptr } }, splitPaneContextMenu, splitPaneMenu);

        // add menu separator
        const auto separatorAutoItem = AppBarSeparator{};

        splitPaneMenu.SecondaryCommands().Append(separatorAutoItem);

        for (auto profileIndex = 0; profileIndex < activeProfileCount; profileIndex++)
        {
            const auto profile = activeProfiles.GetAt(profileIndex);
            const auto profileName = profile.Name();
            const auto profileIcon = profile.Icon().Resolved();

            NewTerminalArgs args{};
            args.Profile(profileName);

            MUX::Controls::CommandBarFlyout splitPaneContextMenu{};
            makeItem(splitPaneRightText, profileIcon, ActionAndArgs{ ShortcutAction::SplitPane, SplitPaneArgs{ SplitType::Manual, SplitDirection::Right, .5, args } }, splitPaneContextMenu);
            makeItem(splitPaneDownText, profileIcon, ActionAndArgs{ ShortcutAction::SplitPane, SplitPaneArgs{ SplitType::Manual, SplitDirection::Down, .5, args } }, splitPaneContextMenu);
            makeItem(splitPaneUpText, profileIcon, ActionAndArgs{ ShortcutAction::SplitPane, SplitPaneArgs{ SplitType::Manual, SplitDirection::Up, .5, args } }, splitPaneContextMenu);
            makeItem(splitPaneLeftText, profileIcon, ActionAndArgs{ ShortcutAction::SplitPane, SplitPaneArgs{ SplitType::Manual, SplitDirection::Left, .5, args } }, splitPaneContextMenu);

            makeContextItem(profileName, profileIcon, splitPaneToolTipText, ActionAndArgs{ ShortcutAction::SplitPane, SplitPaneArgs{ SplitType::Manual, SplitDirection::Automatic, .5, args } }, splitPaneContextMenu, splitPaneMenu);
        }

        makeMenuItem(RS_(L"SplitPaneText"), L"\xF246", splitPaneMenu, menu);

        // Only wire up "Close Pane" if there's multiple panes.
        if (_GetFocusedTabImpl()->GetLeafPaneCount() > 1)
        {
            MUX::Controls::CommandBarFlyout swapPaneMenu{};
            const auto rootPane = _GetFocusedTabImpl()->GetRootPane();
            const auto mruPanes = _GetFocusedTabImpl()->GetMruPanes();
            auto activePane = _GetFocusedTabImpl()->GetActivePane();
            rootPane->WalkTree([&](auto p) {
                if (const auto& c{ p->GetTerminalControl() })
                {
                    if (c == control)
                    {
                        activePane = p;
                    }
                }
            });

            if (auto neighbor = rootPane->NavigateDirection(activePane, FocusDirection::Down, mruPanes))
            {
                makeItem(RS_(L"SwapPaneDownText"), neighbor->GetProfile().Icon().Resolved(), ActionAndArgs{ ShortcutAction::SwapPane, SwapPaneArgs{ FocusDirection::Down } }, swapPaneMenu);
            }

            if (auto neighbor = rootPane->NavigateDirection(activePane, FocusDirection::Right, mruPanes))
            {
                makeItem(RS_(L"SwapPaneRightText"), neighbor->GetProfile().Icon().Resolved(), ActionAndArgs{ ShortcutAction::SwapPane, SwapPaneArgs{ FocusDirection::Right } }, swapPaneMenu);
            }

            if (auto neighbor = rootPane->NavigateDirection(activePane, FocusDirection::Up, mruPanes))
            {
                makeItem(RS_(L"SwapPaneUpText"), neighbor->GetProfile().Icon().Resolved(), ActionAndArgs{ ShortcutAction::SwapPane, SwapPaneArgs{ FocusDirection::Up } }, swapPaneMenu);
            }

            if (auto neighbor = rootPane->NavigateDirection(activePane, FocusDirection::Left, mruPanes))
            {
                makeItem(RS_(L"SwapPaneLeftText"), neighbor->GetProfile().Icon().Resolved(), ActionAndArgs{ ShortcutAction::SwapPane, SwapPaneArgs{ FocusDirection::Left } }, swapPaneMenu);
            }

            makeMenuItem(RS_(L"SwapPaneText"), L"\xF1CB", swapPaneMenu, menu);

            makeItem(RS_(L"TogglePaneZoomText"), L"\xE8A3", ActionAndArgs{ ShortcutAction::TogglePaneZoom, nullptr }, menu);
            makeItem(RS_(L"CloseOtherPanesText"), L"\xE89F", ActionAndArgs{ ShortcutAction::CloseOtherPanes, nullptr }, menu);
            makeItem(RS_(L"PaneClose"), L"\xE89F", ActionAndArgs{ ShortcutAction::ClosePane, nullptr }, menu);
        }

        if (control.ConnectionState() >= ConnectionState::Closed)
        {
            makeItem(RS_(L"RestartConnectionText"), L"\xE72C", ActionAndArgs{ ShortcutAction::RestartConnection, nullptr }, menu);
        }

        if (withSelection)
        {
            makeItem(RS_(L"SearchWebText"), L"\xF6FA", ActionAndArgs{ ShortcutAction::SearchForText, nullptr }, menu);
        }

        makeItem(RS_(L"TabClose"), L"\xE711", ActionAndArgs{ ShortcutAction::CloseTab, CloseTabArgs{ _GetFocusedTabIndex().value() } }, menu);
    }

    void TerminalPage::_PopulateQuickFixMenu(const TermControl& control,
                                             const Controls::MenuFlyout& menu)
    {
        if (!control || !menu)
        {
            return;
        }

        // Helper lambda for dispatching a SendInput ActionAndArgs onto the
        // ShortcutActionDispatch. Used below to wire up each menu entry to the
        // respective action. Then clear the quick fix menu.
        auto weak = get_weak();
        auto makeCallback = [weak](const hstring& suggestion) {
            return [weak, suggestion](auto&&, auto&&) {
                if (auto page{ weak.get() })
                {
                    const auto actionAndArgs = ActionAndArgs{ ShortcutAction::SendInput, SendInputArgs{ hstring{ L"\u0003" } + suggestion } };
                    page->_actionDispatch->DoAction(actionAndArgs);
                    if (auto ctrl = page->_GetActiveControl())
                    {
                        ctrl.ClearQuickFix();
                    }

                    TraceLoggingWrite(
                        g_hTerminalAppProvider,
                        "QuickFixSuggestionUsed",
                        TraceLoggingDescription("Event emitted when a winget suggestion from is used"),
                        TraceLoggingValue("QuickFixMenu", "Source"),
                        TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
                        TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));
                }
            };
        };

        // Wire up each item to the action that should be performed. By actually
        // connecting these to actions, we ensure the implementation is
        // consistent. This also leaves room for customizing this menu with
        // actions in the future.

        menu.Items().Clear();
        const auto quickFixes = control.CommandHistory().QuickFixes();
        for (const auto& qf : quickFixes)
        {
            MenuFlyoutItem item{};

            auto iconElement = UI::IconPathConverter::IconWUX(L"\ue74c");
            Automation::AutomationProperties::SetAccessibilityView(iconElement, Automation::Peers::AccessibilityView::Raw);
            item.Icon(iconElement);

            item.Text(qf);
            item.Click(makeCallback(qf));
            ToolTipService::SetToolTip(item, box_value(qf));
            menu.Items().Append(item);
        }
    }

    // Handler for our WindowProperties's PropertyChanged event. We'll use this
    // to pop the "Identify Window" toast when the user renames our window.
    void TerminalPage::_windowPropertyChanged(const IInspectable& /*sender*/, const WUX::Data::PropertyChangedEventArgs& args)
    {
        if (args.PropertyName() != L"WindowName")
        {
            return;
        }

        // DON'T display the confirmation if this is the name we were
        // given on startup!
        if (_startupState == StartupState::Initialized)
        {
            IdentifyWindow();
        }
    }

    void TerminalPage::_onTabDragStarting(const winrt::Microsoft::UI::Xaml::Controls::TabView&,
                                          const winrt::Microsoft::UI::Xaml::Controls::TabViewTabDragStartingEventArgs& e)
    {
        // Get the tab impl from this event.
        const auto eventTab = e.Tab();
        const auto tabBase = _GetTabByTabViewItem(eventTab);
        winrt::com_ptr<Tab> tabImpl;
        tabImpl.copy_from(winrt::get_self<Tab>(tabBase));
        if (tabImpl)
        {
            // First: stash the tab we started dragging.
            // We're going to be asked for this.
            _stashed.draggedTab = tabImpl;

            // Stash the offset from where we started the drag to the
            // tab's origin. We'll use that offset in the future to help
            // position the dropped window.
            const auto inverseScale = 1.0f / static_cast<float>(eventTab.XamlRoot().RasterizationScale());
            POINT cursorPos;
            GetCursorPos(&cursorPos);
            ScreenToClient(*_hostingHwnd, &cursorPos);
            _stashed.dragOffset.X = cursorPos.x * inverseScale;
            _stashed.dragOffset.Y = cursorPos.y * inverseScale;

            // Into the DataPackage, let's stash our own window ID.
            const auto id{ _WindowProperties.WindowId() };

            // Get our PID
            const auto pid{ GetCurrentProcessId() };

            e.Data().Properties().Insert(L"windowId", winrt::box_value(id));
            e.Data().Properties().Insert(L"pid", winrt::box_value<uint32_t>(pid));
            e.Data().RequestedOperation(DataPackageOperation::Move);

            // The next thing that will happen:
            //  * Another TerminalPage will get a TabStripDragOver, then get a
            //    TabStripDrop
            //    * This will be handled by the _other_ page asking the monarch
            //      to ask us to send our content to them.
            //  * We'll get a TabDroppedOutside to indicate that this tab was
            //    dropped _not_ on a TabView.
            //    * This will be handled by _onTabDroppedOutside, which will
            //      raise a MoveContent (to a new window) event.
        }
    }

    void TerminalPage::_onTabStripDragOver(const winrt::Windows::Foundation::IInspectable& /*sender*/,
                                           const winrt::Windows::UI::Xaml::DragEventArgs& e)
    {
        // We must mark that we can accept the drag/drop. The system will never
        // call TabStripDrop on us if we don't indicate that we're willing.
        const auto& props{ e.DataView().Properties() };
        if (props.HasKey(L"windowId") &&
            props.HasKey(L"pid") &&
            (winrt::unbox_value_or<uint32_t>(props.TryLookup(L"pid"), 0u) == GetCurrentProcessId()))
        {
            e.AcceptedOperation(DataPackageOperation::Move);
        }

        // You may think to yourself, this is a great place to increase the
        // width of the TabView artificially, to make room for the new tab item.
        // However, we'll never get a message that the tab left the tab view
        // (without being dropped). So there's no good way to resize back down.
    }

    // Method Description:
    // - Called on the TARGET of a tab drag/drop. We'll unpack the DataPackage
    //   to find who the tab came from. We'll then ask the Monarch to ask the
    //   sender to move that tab to us.
    void TerminalPage::_onTabStripDrop(winrt::Windows::Foundation::IInspectable /*sender*/,
                                       winrt::Windows::UI::Xaml::DragEventArgs e)
    {
        // Get the PID and make sure it is the same as ours.
        if (const auto& pidObj{ e.DataView().Properties().TryLookup(L"pid") })
        {
            const auto pid{ winrt::unbox_value_or<uint32_t>(pidObj, 0u) };
            if (pid != GetCurrentProcessId())
            {
                // The PID doesn't match ours. We can't handle this drop.
                return;
            }
        }
        else
        {
            // No PID? We can't handle this drop. Bail.
            return;
        }

        const auto& windowIdObj{ e.DataView().Properties().TryLookup(L"windowId") };
        if (windowIdObj == nullptr)
        {
            // No windowId? Bail.
            return;
        }
        const uint64_t src{ winrt::unbox_value<uint64_t>(windowIdObj) };

        // Figure out where in the tab strip we're dropping this tab. Add that
        // index to the request. This is largely taken from the WinUI sample
        // app.

        // First we need to get the position in the List to drop to
        auto index = -1;

        // Determine which items in the list our pointer is between.
        for (auto i = 0u; i < _tabView.TabItems().Size(); i++)
        {
            if (const auto& item{ _tabView.ContainerFromIndex(i).try_as<winrt::MUX::Controls::TabViewItem>() })
            {
                const auto posX{ e.GetPosition(item).X }; // The point of the drop, relative to the tab
                const auto itemWidth{ item.ActualWidth() }; // The right of the tab
                // If the drag point is on the left half of the tab, then insert here.
                if (posX < itemWidth / 2)
                {
                    index = i;
                    break;
                }
            }
        }

        // `this` is safe to use
        const auto request = winrt::make_self<RequestReceiveContentArgs>(src, _WindowProperties.WindowId(), index);

        // This will go up to the monarch, who will then dispatch the request
        // back down to the source TerminalPage, who will then perform a
        // RequestMoveContent to move their tab to us.
        RequestReceiveContent.raise(*this, *request);
    }

    // Method Description:
    // - This is called on the drag/drop SOURCE TerminalPage, when the monarch has
    //   requested that we send our tab to another window. We'll need to
    //   serialize the tab, and send it to the monarch, who will then send it to
    //   the destination window.
    // - Fortunately, sending the tab is basically just a MoveTab action, so we
    //   can largely reuse that.
    void TerminalPage::SendContentToOther(winrt::TerminalApp::RequestReceiveContentArgs args)
    {
        // validate that we're the source window of the tab in this request
        if (args.SourceWindow() != _WindowProperties.WindowId())
        {
            return;
        }
        if (!_stashed.draggedTab)
        {
            return;
        }

        _sendDraggedTabToWindow(winrt::to_hstring(args.TargetWindow()), args.TabIndex(), std::nullopt);
    }

    void TerminalPage::_onTabDroppedOutside(winrt::IInspectable /*sender*/,
                                            winrt::MUX::Controls::TabViewTabDroppedOutsideEventArgs /*e*/)
    {
        // Get the current pointer point from the CoreWindow
        const auto& pointerPoint{ CoreWindow::GetForCurrentThread().PointerPosition() };

        // This is called when a tab FROM OUR WINDOW was dropped outside the
        // tabview. We already know which tab was being dragged. We'll just
        // invoke a moveTab action with the target window being -1. That will
        // force the creation of a new window.

        if (!_stashed.draggedTab)
        {
            return;
        }

        // We need to convert the pointer point to a point that we can use
        // to position the new window. We'll use the drag offset from before
        // so that the tab in the new window is positioned so that it's
        // basically still directly under the cursor.

        // -1 is the magic number for "new window"
        // 0 as the tab index, because we don't care. It's making a new window. It'll be the only tab.
        const winrt::Windows::Foundation::Point adjusted = {
            pointerPoint.X - _stashed.dragOffset.X,
            pointerPoint.Y - _stashed.dragOffset.Y,
        };
        _sendDraggedTabToWindow(winrt::hstring{ L"-1" }, 0, adjusted);
    }

    void TerminalPage::_sendDraggedTabToWindow(const winrt::hstring& windowId,
                                               const uint32_t tabIndex,
                                               std::optional<winrt::Windows::Foundation::Point> dragPoint)
    {
        auto startupActions = _stashed.draggedTab->BuildStartupActions(BuildStartupKind::Content);
        _DetachTabFromWindow(_stashed.draggedTab);

        _MoveContent(std::move(startupActions), windowId, tabIndex, dragPoint);
        // _RemoveTab will make sure to null out the _stashed.draggedTab
        _RemoveTab(*_stashed.draggedTab);
    }

    /// <summary>
    /// Creates a sub flyout menu for profile items in the split button menu that when clicked will show a menu item for
    /// Run as Administrator
    /// </summary>
    /// <param name="profileIndex">The index for the profileMenuItem</param>
    /// <returns>MenuFlyout that will show when the context is request on a profileMenuItem</returns>
    WUX::Controls::MenuFlyout TerminalPage::_CreateRunAsAdminFlyout(int profileIndex)
    {
        // Create the MenuFlyout and set its placement
        WUX::Controls::MenuFlyout profileMenuItemFlyout{};
        profileMenuItemFlyout.Placement(WUX::Controls::Primitives::FlyoutPlacementMode::BottomEdgeAlignedRight);

        // Create the menu item and an icon to use in the menu
        WUX::Controls::MenuFlyoutItem runAsAdminItem{};
        WUX::Controls::FontIcon adminShieldIcon{};

        adminShieldIcon.Glyph(L"\xEA18");
        adminShieldIcon.FontFamily(Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });

        runAsAdminItem.Icon(adminShieldIcon);
        runAsAdminItem.Text(RS_(L"RunAsAdminFlyout/Text"));

        // Click handler for the flyout item
        runAsAdminItem.Click([profileIndex, weakThis{ get_weak() }](auto&&, auto&&) {
            if (auto page{ weakThis.get() })
            {
                TraceLoggingWrite(
                    g_hTerminalAppProvider,
                    "NewTabMenuItemElevateSubmenuItemClicked",
                    TraceLoggingDescription("Event emitted when the elevate submenu item from the new tab menu is invoked"),
                    TraceLoggingValue(page->NumberOfTabs(), "TabCount", "The count of tabs currently opened in this window"),
                    TraceLoggingKeyword(MICROSOFT_KEYWORD_MEASURES),
                    TelemetryPrivacyDataTag(PDT_ProductAndServiceUsage));

                NewTerminalArgs args{ profileIndex };
                args.Elevate(true);
                page->_OpenNewTerminalViaDropdown(args);
            }
        });

        profileMenuItemFlyout.Items().Append(runAsAdminItem);

        return profileMenuItemFlyout;
    }

    namespace
    {
        struct ConsoleVisual
        {
            const wchar_t* displayName;
            const wchar_t* glyph;
            Windows::UI::Color accent;
        };

        std::wstring toLowerSidebar(std::wstring_view sv)
        {
            std::wstring out(sv);
            std::transform(out.begin(), out.end(), out.begin(), [](wchar_t ch) {
                return static_cast<wchar_t>(std::towlower(ch));
            });
            return out;
        }

        ConsoleVisual getConsoleVisual(std::wstring_view agentRaw)
        {
            const auto lower = toLowerSidebar(agentRaw);
            if (lower == L"grok" || lower.find(L"grok") != std::wstring::npos)
            {
                return { L"Grok", L"\xE945", Windows::UI::ColorHelper::FromArgb(255, 255, 140, 0) };
            }
            if (lower == L"agy" || lower.find(L"antigravity") != std::wstring::npos)
            {
                return { L"Antigravity", L"\xE734", Windows::UI::ColorHelper::FromArgb(255, 0, 183, 255) };
            }
            if (lower == L"opencode" || lower.find(L"opencode") != std::wstring::npos)
            {
                return { L"OpenCode", L"\xE943", Windows::UI::ColorHelper::FromArgb(255, 46, 204, 113) };
            }
            if (lower == L"codex" || lower.find(L"codex") != std::wstring::npos)
            {
                return { L"Codex", L"\xE99A", Windows::UI::ColorHelper::FromArgb(255, 168, 85, 247) };
            }
            if (lower == L"copilot" || lower.find(L"copilot") != std::wstring::npos)
            {
                return { L"Copilot", L"\xE8F2", Windows::UI::ColorHelper::FromArgb(255, 59, 130, 246) };
            }
            if (lower == L"claude" || lower.find(L"claude") != std::wstring::npos)
            {
                return { L"Claude", L"\xE8F2", Windows::UI::ColorHelper::FromArgb(255, 217, 119, 87) };
            }
            if (lower == L"pwsh" || lower == L"powershell" || lower.find(L"powershell") != std::wstring::npos)
            {
                return { L"PowerShell", L"\xE756", Windows::UI::ColorHelper::FromArgb(255, 37, 99, 235) };
            }
            if (lower == L"cmd")
            {
                return { L"Command Prompt", L"\xE756", Windows::UI::ColorHelper::FromArgb(255, 148, 163, 184) };
            }
            if (lower == L"wsl")
            {
                return { L"WSL", L"\xE756", Windows::UI::ColorHelper::FromArgb(255, 233, 84, 32) };
            }
            if (lower == L"ssh")
            {
                return { L"SSH", L"\xE968", Windows::UI::ColorHelper::FromArgb(255, 20, 184, 166) };
            }
            if (lower == L"web")
            {
                return { L"Web", L"\xE774", Windows::UI::ColorHelper::FromArgb(255, 56, 189, 248) };
            }
            if (lower == L"win32")
            {
                return { L"Win32", L"\xE737", Windows::UI::ColorHelper::FromArgb(255, 245, 158, 11) };
            }
            if (lower == L"settings")
            {
                return { L"Settings", L"\xE713", Windows::UI::ColorHelper::FromArgb(255, 156, 163, 175) };
            }
            if (lower == L"launcher")
            {
                return { L"Launcher", L"\xE8A9", Windows::UI::ColorHelper::FromArgb(255, 250, 204, 21) };
            }
            return { L"Console", L"\xE756", Windows::UI::ColorHelper::FromArgb(255, 148, 163, 184) };
        }

        int parseIssueSortNumber(std::wstring_view issue)
        {
            std::wstring_view digits = issue;
            const auto hashPos = digits.find(L'#');
            if (hashPos != std::wstring_view::npos)
            {
                digits = digits.substr(hashPos + 1);
            }
            int value = 0;
            bool found = false;
            for (const wchar_t ch : digits)
            {
                if (ch >= L'0' && ch <= L'9')
                {
                    found = true;
                    value = value * 10 + (ch - L'0');
                    if (value > 99999999)
                    {
                        break;
                    }
                }
                else if (found)
                {
                    break;
                }
            }
            return found ? value : INT_MAX;
        }

        std::filesystem::path getSidebarConfigPath()
        {
            try
            {
                const auto localFolder = Windows::Storage::ApplicationData::Current().LocalFolder().Path();
                return std::filesystem::path{ std::wstring_view{ localFolder } } / L"sidebar-layout.cfg";
            }
            catch (...)
            {
                wchar_t* localAppData = nullptr;
                size_t len = 0;
                if (_wdupenv_s(&localAppData, &len, L"LOCALAPPDATA") == 0 && localAppData)
                {
                    std::filesystem::path p = std::filesystem::path(localAppData) / L"TabbedTerminal" / L"sidebar-layout.cfg";
                    std::free(localAppData);
                    return p;
                }
                return {};
            }
        }
    }

    bool TerminalPage::_IsVerticalTabMode() const
    {
        if (!_settings)
        {
            return false;
        }
        const auto tabPos = _settings.GlobalSettings().TabPosition();
        return tabPos == TabPosition::Left || tabPos == TabPosition::Right;
    }

    WUX::FrameworkElement TerminalPage::_GetVerticalTabAnchor(const winrt::com_ptr<Tab>& tabImpl) const
    {
        if (!_verticalTabListView || !tabImpl)
        {
            return nullptr;
        }
        for (size_t i = 0; i < _verticalDisplayTabs.size() && i < _verticalTabListView.Items().Size(); ++i)
        {
            if (auto t = _verticalDisplayTabs[i].get(); t && t.get() == tabImpl.get())
            {
                return _verticalTabListView.Items().GetAt(gsl::narrow_cast<uint32_t>(i)).try_as<WUX::FrameworkElement>();
            }
        }
        return nullptr;
    }

    void TerminalPage::_LoadSidebarPreferences()
    {
        try
        {
            const auto path = getSidebarConfigPath();
            if (path.empty() || !std::filesystem::exists(path))
            {
                return;
            }
            std::wifstream in(path);
            if (!in.is_open())
            {
                return;
            }
            std::wstring line;
            while (std::getline(in, line))
            {
                if (!line.empty() && line.back() == L'\r')
                {
                    line.pop_back();
                }
                const auto eq = line.find(L'=');
                if (eq == std::wstring::npos)
                {
                    continue;
                }
                const auto key = line.substr(0, eq);
                const auto val = line.substr(eq + 1);
                if (key == L"groupBy")
                {
                    const int mode = _wtoi(val.c_str());
                    if (mode >= 0 && mode <= 4)
                    {
                        _sidebarGroupMode = static_cast<SidebarGroupMode>(mode);
                    }
                }
                else if (key == L"sortBy")
                {
                    const int mode = _wtoi(val.c_str());
                    if (mode >= 0 && mode <= 4)
                    {
                        _sidebarSortMode = static_cast<SidebarSortMode>(mode);
                    }
                }
                else if (key == L"groupOrder")
                {
                    _sidebarGroupOrder.clear();
                    std::wistringstream ss(val);
                    std::wstring item;
                    while (std::getline(ss, item, L'|'))
                    {
                        if (!item.empty())
                        {
                            _sidebarGroupOrder.push_back(item);
                        }
                    }
                }
                else if (key == L"customSwarms")
                {
                    _customSwarms.clear();
                    std::unordered_set<std::wstring> seen;
                    std::wistringstream ss(val);
                    std::wstring item;
                    while (std::getline(ss, item, L'|'))
                    {
                        const auto trimmed = AgentSessionEnumerator::detail::TrimW(item);
                        const auto low = toLowerSidebar(trimmed);
                        if (!trimmed.empty() && low != L"ungrouped" && seen.insert(low).second)
                        {
                            _customSwarms.push_back(trimmed);
                        }
                    }
                }
            }
        }
        catch (...)
        {
        }
    }

    void TerminalPage::_SaveSidebarPreferences() const
    {
        try
        {
            const auto path = getSidebarConfigPath();
            if (path.empty())
            {
                return;
            }
            std::error_code ec;
            std::filesystem::create_directories(path.parent_path(), ec);
            std::wofstream out(path, std::ios::trunc);
            if (!out.is_open())
            {
                return;
            }
            out << L"groupBy=" << static_cast<int>(_sidebarGroupMode) << L"\n";
            out << L"sortBy=" << static_cast<int>(_sidebarSortMode) << L"\n";
            out << L"groupOrder=";
            for (size_t i = 0; i < _sidebarGroupOrder.size(); ++i)
            {
                if (i > 0)
                {
                    out << L'|';
                }
                out << _sidebarGroupOrder[i];
            }
            out << L"\n";
            out << L"customSwarms=";
            for (size_t i = 0; i < _customSwarms.size(); ++i)
            {
                if (i > 0)
                {
                    out << L'|';
                }
                out << _customSwarms[i];
            }
            out << L"\n";
        }
        catch (...)
        {
        }
    }

    // Vertical tab sidebar: add a 2-line entry for a new tab
    void TerminalPage::_AddVerticalTabEntry(const winrt::TerminalApp::Tab& tab, uint32_t /*index*/)
    {
        if (!_verticalTabListView)
        {
            return;
        }

        auto tabImpl = _GetTabImpl(tab);
        if (!tabImpl)
        {
            return;
        }

        struct VerticalTabRowWidgets
        {
            WUX::Controls::Grid rootGrid{ nullptr };
            WUX::Controls::Border colorBar{ nullptr };
            Microsoft::UI::Xaml::Controls::ProgressRing spinner{ nullptr };
            WUX::Controls::Border turnStateBadge{ nullptr };
            WUX::Controls::FontIcon turnStateIcon{ nullptr };
            WUX::Controls::TextBlock titleText{ nullptr };
            WUX::Controls::Border agentBadge{ nullptr };
            WUX::Controls::TextBlock agentText{ nullptr };
            WUX::Controls::Border swarmBadge{ nullptr };
            WUX::Controls::TextBlock swarmText{ nullptr };
            WUX::Controls::Border issueBadge{ nullptr };
            WUX::Controls::TextBlock issueText{ nullptr };
            WUX::Controls::Border modelBadge{ nullptr };
            WUX::Controls::TextBlock modelText{ nullptr };
            WUX::Controls::Border branchBadge{ nullptr };
            WUX::Controls::TextBlock branchText{ nullptr };
            WUX::Controls::TextBlock folderText{ nullptr };
            WUX::Controls::Button gitChangesBtn{ nullptr };
            WUX::Controls::TextBlock gitChangesText{ nullptr };
            WUX::Controls::Button prRefsBtn{ nullptr };
            WUX::Controls::Button issueRefsBtn{ nullptr };
            WUX::Controls::FontIcon bellIcon{ nullptr };
            WUX::Controls::Button closeBtn{ nullptr };
            WUX::DispatcherTimer bellFlashTimer{ nullptr };
            int bellFlashTicks{ 0 };
        };

        auto w = std::make_shared<VerticalTabRowWidgets>();

        // Root Grid: [ColorBar (4px) | Spinner (Auto) | 2-line TextStack (*) | Close (Auto)]
        auto grid = WUX::Controls::Grid();
        grid.Padding(WUX::ThicknessHelper::FromLengths(4, 4, 4, 4));
        grid.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(4));
        grid.BorderThickness(WUX::ThicknessHelper::FromUniformLength(1));
        grid.BorderBrush(WUX::Media::SolidColorBrush{ Windows::UI::Colors::Transparent() });
        grid.Background(WUX::Media::SolidColorBrush{ Windows::UI::Colors::Transparent() });

        WUX::Controls::ColumnDefinition colorCol;
        colorCol.Width(WUX::GridLengthHelper::FromPixels(4));
        WUX::Controls::ColumnDefinition spinnerCol;
        spinnerCol.Width(WUX::GridLengthHelper::Auto());
        WUX::Controls::ColumnDefinition titleCol;
        titleCol.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
        WUX::Controls::ColumnDefinition gitChgCol;
        gitChgCol.Width(WUX::GridLengthHelper::Auto());
        WUX::Controls::ColumnDefinition prRefsCol;
        prRefsCol.Width(WUX::GridLengthHelper::Auto());
        WUX::Controls::ColumnDefinition issueRefsCol;
        issueRefsCol.Width(WUX::GridLengthHelper::Auto());
        WUX::Controls::ColumnDefinition bellCol;
        bellCol.Width(WUX::GridLengthHelper::Auto());
        WUX::Controls::ColumnDefinition closeCol;
        closeCol.Width(WUX::GridLengthHelper::Auto());
        grid.ColumnDefinitions().Append(colorCol);
        grid.ColumnDefinitions().Append(spinnerCol);
        grid.ColumnDefinitions().Append(titleCol);
        grid.ColumnDefinitions().Append(gitChgCol);
        grid.ColumnDefinitions().Append(prRefsCol);
        grid.ColumnDefinitions().Append(issueRefsCol);
        grid.ColumnDefinitions().Append(bellCol);
        grid.ColumnDefinitions().Append(closeCol);

        // Color indicator bar
        auto colorBar = WUX::Controls::Border();
        colorBar.Width(4);
        colorBar.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(2));
        colorBar.Margin(WUX::ThicknessHelper::FromLengths(0, 1, 6, 1));
        colorBar.Background(WUX::Media::SolidColorBrush{ Windows::UI::Colors::Transparent() });
        colorBar.VerticalAlignment(WUX::VerticalAlignment::Stretch);
        WUX::Controls::Grid::SetColumn(colorBar, 0);
        grid.Children().Append(colorBar);

        // Progress spinner
        Microsoft::UI::Xaml::Controls::ProgressRing spinner;
        spinner.Width(14);
        spinner.Height(14);
        spinner.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 5, 0));
        spinner.IsActive(false);
        spinner.Visibility(WUX::Visibility::Collapsed);
        spinner.VerticalAlignment(WUX::VerticalAlignment::Center);
        WUX::Controls::Grid::SetColumn(spinner, 1);
        grid.Children().Append(spinner);

        // Agent turn status badge (Completed / Waiting on you)
        auto turnStateBadge = WUX::Controls::Border();
        turnStateBadge.Width(18);
        turnStateBadge.Height(18);
        turnStateBadge.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(9));
        turnStateBadge.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 5, 0));
        turnStateBadge.BorderThickness(WUX::ThicknessHelper::FromUniformLength(1));
        turnStateBadge.VerticalAlignment(WUX::VerticalAlignment::Center);
        turnStateBadge.HorizontalAlignment(WUX::HorizontalAlignment::Center);
        turnStateBadge.Visibility(WUX::Visibility::Collapsed);
        WUX::Controls::FontIcon turnStateIcon;
        turnStateIcon.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
        turnStateIcon.FontSize(10.5);
        turnStateIcon.HorizontalAlignment(WUX::HorizontalAlignment::Center);
        turnStateIcon.VerticalAlignment(WUX::VerticalAlignment::Center);
        turnStateBadge.Child(turnStateIcon);
        WUX::Controls::Grid::SetColumn(turnStateBadge, 1);
        grid.Children().Append(turnStateBadge);

        // 2-line content stack
        auto textStack = WUX::Controls::StackPanel();
        textStack.Orientation(WUX::Controls::Orientation::Vertical);
        textStack.Spacing(2);
        textStack.VerticalAlignment(WUX::VerticalAlignment::Center);
        WUX::Controls::Grid::SetColumn(textStack, 2);

        // Line 1: Title
        auto titleText = WUX::Controls::TextBlock();
        titleText.FontSize(12.5);
        titleText.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
        titleText.TextTrimming(WUX::TextTrimming::CharacterEllipsis);
        titleText.MaxLines(1);
        textStack.Children().Append(titleText);

        // Line 2: [Console badge] [Model badge] [Swarm badge] [GH Issue badge] [Branch/WT badge] [Working Folder]
        auto subGrid = WUX::Controls::Grid();
        WUX::Controls::ColumnDefinition agentCol, modelCol, swarmCol, issueCol, branchCol, folderCol;
        agentCol.Width(WUX::GridLengthHelper::Auto());
        modelCol.Width(WUX::GridLengthHelper::Auto());
        swarmCol.Width(WUX::GridLengthHelper::Auto());
        issueCol.Width(WUX::GridLengthHelper::Auto());
        branchCol.Width(WUX::GridLengthHelper::Auto());
        folderCol.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
        subGrid.ColumnDefinitions().Append(agentCol);
        subGrid.ColumnDefinitions().Append(modelCol);
        subGrid.ColumnDefinitions().Append(swarmCol);
        subGrid.ColumnDefinitions().Append(issueCol);
        subGrid.ColumnDefinitions().Append(branchCol);
        subGrid.ColumnDefinitions().Append(folderCol);

        auto agentBadge = WUX::Controls::Border();
        agentBadge.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(3));
        agentBadge.BorderThickness(WUX::ThicknessHelper::FromUniformLength(1));
        agentBadge.Padding(WUX::ThicknessHelper::FromLengths(4, 0, 4, 1));
        agentBadge.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 4, 0));
        agentBadge.VerticalAlignment(WUX::VerticalAlignment::Center);
        auto agentText = WUX::Controls::TextBlock();
        agentText.FontSize(9.5);
        agentText.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
        agentBadge.Child(agentText);
        WUX::Controls::Grid::SetColumn(agentBadge, 0);
        subGrid.Children().Append(agentBadge);

        auto modelBadge = WUX::Controls::Border();
        modelBadge.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(3));
        modelBadge.Padding(WUX::ThicknessHelper::FromLengths(4, 0, 4, 1));
        modelBadge.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 4, 0));
        modelBadge.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(58, 99, 102, 241) });
        modelBadge.VerticalAlignment(WUX::VerticalAlignment::Center);
        modelBadge.Visibility(WUX::Visibility::Collapsed);
        auto modelText = WUX::Controls::TextBlock();
        modelText.FontSize(9.5);
        modelText.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
        modelBadge.Child(modelText);
        WUX::Controls::Grid::SetColumn(modelBadge, 1);
        subGrid.Children().Append(modelBadge);

        auto swarmBadge = WUX::Controls::Border();
        swarmBadge.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(3));
        swarmBadge.Padding(WUX::ThicknessHelper::FromLengths(4, 0, 4, 1));
        swarmBadge.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 4, 0));
        swarmBadge.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(56, 168, 85, 247) });
        swarmBadge.VerticalAlignment(WUX::VerticalAlignment::Center);
        swarmBadge.Visibility(WUX::Visibility::Collapsed);
        auto swarmText = WUX::Controls::TextBlock();
        swarmText.FontSize(9.5);
        swarmText.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
        swarmBadge.Child(swarmText);
        WUX::Controls::Grid::SetColumn(swarmBadge, 2);
        subGrid.Children().Append(swarmBadge);

        auto issueBadge = WUX::Controls::Border();
        issueBadge.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(3));
        issueBadge.Padding(WUX::ThicknessHelper::FromLengths(4, 0, 4, 1));
        issueBadge.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 4, 0));
        issueBadge.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(72, 255, 193, 7) });
        issueBadge.VerticalAlignment(WUX::VerticalAlignment::Center);
        issueBadge.Visibility(WUX::Visibility::Collapsed);
        auto issueText = WUX::Controls::TextBlock();
        issueText.FontSize(9.5);
        issueText.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
        issueBadge.Child(issueText);
        WUX::Controls::Grid::SetColumn(issueBadge, 3);
        subGrid.Children().Append(issueBadge);

        auto branchBadge = WUX::Controls::Border();
        branchBadge.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(3));
        branchBadge.Padding(WUX::ThicknessHelper::FromLengths(4, 0, 4, 1));
        branchBadge.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 4, 0));
        branchBadge.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(54, 16, 185, 129) });
        branchBadge.VerticalAlignment(WUX::VerticalAlignment::Center);
        branchBadge.Visibility(WUX::Visibility::Collapsed);
        auto branchText = WUX::Controls::TextBlock();
        branchText.FontSize(9.5);
        branchText.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
        branchText.TextTrimming(WUX::TextTrimming::CharacterEllipsis);
        branchText.MaxWidth(110);
        branchBadge.Child(branchText);
        WUX::Controls::Grid::SetColumn(branchBadge, 4);
        subGrid.Children().Append(branchBadge);

        auto folderText = WUX::Controls::TextBlock();
        folderText.FontSize(10.5);
        folderText.Opacity(0.75);
        folderText.TextTrimming(WUX::TextTrimming::CharacterEllipsis);
        folderText.MaxLines(1);
        folderText.VerticalAlignment(WUX::VerticalAlignment::Center);
        WUX::Controls::Grid::SetColumn(folderText, 5);
        subGrid.Children().Append(folderText);

        textStack.Children().Append(subGrid);
        grid.Children().Append(textStack);

        // Compact PR / Issue presence indicator buttons (click to expand grouped list under tab)
        auto makePresenceBtn = [](const wchar_t* glyph, Windows::UI::Color tint) {
            auto btn = WUX::Controls::Button();
            btn.Padding(WUX::ThicknessHelper::FromLengths(3, 1, 3, 1));
            btn.MinWidth(20);
            btn.MinHeight(18);
            btn.Margin(WUX::ThicknessHelper::FromLengths(1, 0, 1, 0));
            btn.VerticalAlignment(WUX::VerticalAlignment::Top);
            btn.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(36, tint.R, tint.G, tint.B) });
            btn.BorderThickness(WUX::ThicknessHelper::FromUniformLength(0));
            btn.Visibility(WUX::Visibility::Collapsed);
            WUX::Controls::FontIcon ic;
            ic.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
            ic.Glyph(glyph);
            ic.FontSize(10.5);
            ic.Foreground(WUX::Media::SolidColorBrush{ tint });
            btn.Content(ic);
            return btn;
        };

        auto gitChangesBtn = WUX::Controls::Button();
        gitChangesBtn.Padding(WUX::ThicknessHelper::FromLengths(4, 1, 4, 1));
        gitChangesBtn.MinWidth(22);
        gitChangesBtn.MinHeight(18);
        gitChangesBtn.Margin(WUX::ThicknessHelper::FromLengths(1, 0, 1, 0));
        gitChangesBtn.VerticalAlignment(WUX::VerticalAlignment::Top);
        gitChangesBtn.BorderThickness(WUX::ThicknessHelper::FromUniformLength(0));
        gitChangesBtn.Visibility(WUX::Visibility::Collapsed);
        auto gitChangesText = WUX::Controls::TextBlock();
        gitChangesText.FontSize(9.5);
        gitChangesText.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
        gitChangesBtn.Content(gitChangesText);
        WUX::Controls::Grid::SetColumn(gitChangesBtn, 3);
        grid.Children().Append(gitChangesBtn);

        auto prRefsBtn = makePresenceBtn(L"\xE8F1", Windows::UI::ColorHelper::FromArgb(255, 168, 85, 247));
        WUX::Controls::Grid::SetColumn(prRefsBtn, 4);
        grid.Children().Append(prRefsBtn);

        auto issueRefsBtn = makePresenceBtn(L"\xE946", Windows::UI::ColorHelper::FromArgb(255, 34, 197, 94));
        WUX::Controls::Grid::SetColumn(issueRefsBtn, 5);
        grid.Children().Append(issueRefsBtn);

        // Bell indicator icon (shown on BEL)
        WUX::Controls::FontIcon bellIcon;
        bellIcon.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
        bellIcon.Glyph(L"\xEA8F");
        bellIcon.FontSize(11);
        bellIcon.Margin(WUX::ThicknessHelper::FromLengths(2, 0, 3, 0));
        bellIcon.Foreground(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(255, 251, 191, 36) });
        bellIcon.VerticalAlignment(WUX::VerticalAlignment::Top);
        bellIcon.Visibility(WUX::Visibility::Collapsed);
        WUX::Controls::Grid::SetColumn(bellIcon, 6);
        grid.Children().Append(bellIcon);

        // Close button
        auto closeBtn = WUX::Controls::Button();
        closeBtn.Content(winrt::box_value(L"\xE711"));
        closeBtn.FontFamily(WUX::Media::FontFamily{ L"Segoe MDL2 Assets" });
        closeBtn.FontSize(10);
        closeBtn.Padding(WUX::ThicknessHelper::FromUniformLength(2));
        closeBtn.MinWidth(0);
        closeBtn.MinHeight(0);
        closeBtn.Width(20);
        closeBtn.Height(20);
        closeBtn.VerticalAlignment(WUX::VerticalAlignment::Top);
        closeBtn.Background(WUX::Media::SolidColorBrush{ Windows::UI::Colors::Transparent() });
        closeBtn.BorderThickness(WUX::ThicknessHelper::FromUniformLength(0));
        WUX::Controls::Grid::SetColumn(closeBtn, 7);
        grid.Children().Append(closeBtn);

        w->rootGrid = grid;
        w->colorBar = colorBar;
        w->spinner = spinner;
        w->turnStateBadge = turnStateBadge;
        w->turnStateIcon = turnStateIcon;
        w->titleText = titleText;
        w->agentBadge = agentBadge;
        w->agentText = agentText;
        w->modelBadge = modelBadge;
        w->modelText = modelText;
        w->swarmBadge = swarmBadge;
        w->swarmText = swarmText;
        w->issueBadge = issueBadge;
        w->issueText = issueText;
        w->branchBadge = branchBadge;
        w->branchText = branchText;
        w->folderText = folderText;
        w->gitChangesBtn = gitChangesBtn;
        w->gitChangesText = gitChangesText;
        w->prRefsBtn = prRefsBtn;
        w->issueRefsBtn = issueRefsBtn;
        w->bellIcon = bellIcon;
        w->closeBtn = closeBtn;

        auto weakThisForBtns = get_weak();
        auto weakTabForBtns = tabImpl->get_weak();
        gitChangesBtn.Click([weakThisForBtns, weakTabForBtns](auto&&, auto&&) {
            auto page = weakThisForBtns.get();
            auto t = weakTabForBtns.get();
            if (!page || !t) return;
            if (page->_expandedTabGitChanges.count(t.get())) page->_expandedTabGitChanges.erase(t.get());
            else page->_expandedTabGitChanges.insert(t.get());
            page->_RebuildVerticalTabSidebar();
        });
        prRefsBtn.Click([weakThisForBtns, weakTabForBtns](auto&&, auto&&) {
            auto page = weakThisForBtns.get();
            auto t = weakTabForBtns.get();
            if (!page || !t) return;
            if (page->_expandedTabPrRefs.count(t.get())) page->_expandedTabPrRefs.erase(t.get());
            else page->_expandedTabPrRefs.insert(t.get());
            page->_RebuildVerticalTabSidebar();
        });
        issueRefsBtn.Click([weakThisForBtns, weakTabForBtns](auto&&, auto&&) {
            auto page = weakThisForBtns.get();
            auto t = weakTabForBtns.get();
            if (!page || !t) return;
            if (page->_expandedTabIssueRefs.count(t.get())) page->_expandedTabIssueRefs.erase(t.get());
            else page->_expandedTabIssueRefs.insert(t.get());
            page->_RebuildVerticalTabSidebar();
        });

        auto weakThis = get_weak();
        auto weakTab = tabImpl->get_weak();

        auto refreshVisuals = [weakThis, weakTab, w](bool indented) {
            auto t = weakTab.get();
            if (!t)
            {
                return;
            }

            w->rootGrid.Margin(WUX::ThicknessHelper::FromLengths(indented ? 10.0 : 0.0, 0, 0, 0));

            const auto title = t->Title();
            const auto agent = t->GetEffectiveAgentCommand();
            const auto issue = t->GetWorkingIssue();
            const auto folder = t->GetEffectiveWorkingFolder();
            const auto group = t->GetGroupName();
            const auto liveModel = t->GetLiveModel();
            const auto liveBranch = t->GetLiveGitBranch();
            const bool isWorktree = t->GetLiveIsWorktree();
            const auto wtName = t->GetLiveWorktreeName();
            const bool hasBell = t->TabStatus().BellIndicator();
            const bool progActive = t->TabStatus().IsProgressRingActive();
            const auto turnState = t->GetLiveTurnState();

            w->titleText.Text(title);
            w->bellIcon.Visibility(hasBell ? WUX::Visibility::Visible : WUX::Visibility::Collapsed);

            if (progActive || turnState == Tab::AgentTurnState::Working)
            {
                w->spinner.IsActive(true);
                w->spinner.IsIndeterminate(progActive ? t->TabStatus().IsProgressRingIndeterminate() : true);
                w->spinner.Visibility(WUX::Visibility::Visible);
                w->turnStateBadge.Visibility(WUX::Visibility::Collapsed);
                WUX::Controls::ToolTipService::SetToolTip(w->spinner, winrt::box_value(L"Agent working..."));
            }
            else if (turnState == Tab::AgentTurnState::WaitingOnUser)
            {
                w->spinner.IsActive(false);
                w->spinner.Visibility(WUX::Visibility::Collapsed);
                w->turnStateIcon.Glyph(L"\xE7BA");
                w->turnStateIcon.Foreground(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(255, 251, 191, 36) });
                w->turnStateBadge.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(72, 245, 158, 11) });
                w->turnStateBadge.BorderBrush(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(215, 245, 158, 11) });
                w->turnStateBadge.Visibility(WUX::Visibility::Visible);
                WUX::Controls::ToolTipService::SetToolTip(w->turnStateBadge, winrt::box_value(L"Waiting on you"));
            }
            else if (turnState == Tab::AgentTurnState::Completed)
            {
                w->spinner.IsActive(false);
                w->spinner.Visibility(WUX::Visibility::Collapsed);
                w->turnStateIcon.Glyph(L"\xE73E");
                w->turnStateIcon.Foreground(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(255, 74, 222, 128) });
                w->turnStateBadge.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(52, 34, 197, 94) });
                w->turnStateBadge.BorderBrush(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(185, 34, 197, 94) });
                w->turnStateBadge.Visibility(WUX::Visibility::Visible);
                WUX::Controls::ToolTipService::SetToolTip(w->turnStateBadge, winrt::box_value(L"Turn completed — ready"));
            }
            else
            {
                w->spinner.IsActive(false);
                w->spinner.Visibility(WUX::Visibility::Collapsed);
                w->turnStateBadge.Visibility(WUX::Visibility::Collapsed);
            }

            if (auto page = weakThis.get())
            {
                const int trackedChg = t->GetLiveTrackedChanges();
                const int untrackedChg = t->GetLiveUntrackedChanges();
                const int totalChg = trackedChg + untrackedChg;
                const bool gitExpanded = (page->_expandedTabGitChanges.count(t.get()) > 0);
                w->gitChangesBtn.Visibility(totalChg == 0 ? WUX::Visibility::Collapsed : WUX::Visibility::Visible);
                if (totalChg > 0)
                {
                    std::wstring badgeTxt;
                    if (trackedChg > 0 && untrackedChg > 0) badgeTxt = std::to_wstring(trackedChg) + L"+" + std::to_wstring(untrackedChg);
                    else if (trackedChg > 0) badgeTxt = std::to_wstring(trackedChg);
                    else badgeTxt = L"+" + std::to_wstring(untrackedChg);
                    w->gitChangesText.Text(winrt::hstring{ badgeTxt });
                    const auto tint = (totalChg >= 15)
                                          ? Windows::UI::ColorHelper::FromArgb(255, 239, 68, 68)
                                          : Windows::UI::ColorHelper::FromArgb(255, 245, 158, 11);
                    w->gitChangesText.Foreground(WUX::Media::SolidColorBrush{ tint });
                    w->gitChangesBtn.Background(WUX::Media::SolidColorBrush{
                        Windows::UI::ColorHelper::FromArgb(gitExpanded ? 110 : 44, tint.R, tint.G, tint.B) });
                    WUX::Controls::ToolTipService::SetToolTip(
                        w->gitChangesBtn,
                        winrt::box_value(winrt::hstring{
                            std::to_wstring(trackedChg) + L" tracked, " + std::to_wstring(untrackedChg) +
                            L" untracked change(s) — click to " + (gitExpanded ? L"collapse" : L"expand") }));
                }

                std::vector<GitHubCliHelper::GhItem> openPrs;
                std::vector<GitHubCliHelper::GhItem> openIssues;
                page->_CollectOpenRefsForTab(t, openPrs, openIssues);

                const bool prExpanded = (page->_expandedTabPrRefs.count(t.get()) > 0);
                w->prRefsBtn.Visibility(openPrs.empty() ? WUX::Visibility::Collapsed : WUX::Visibility::Visible);
                if (!openPrs.empty())
                {
                    w->prRefsBtn.Background(WUX::Media::SolidColorBrush{
                        Windows::UI::ColorHelper::FromArgb(prExpanded ? 110 : 36, 168, 85, 247) });
                    WUX::Controls::ToolTipService::SetToolTip(
                        w->prRefsBtn,
                        winrt::box_value(winrt::hstring{
                            std::to_wstring(openPrs.size()) + L" open PR(s) — click to " + (prExpanded ? L"collapse" : L"expand") }));
                }

                const bool issExpanded = (page->_expandedTabIssueRefs.count(t.get()) > 0);
                w->issueRefsBtn.Visibility(openIssues.empty() ? WUX::Visibility::Collapsed : WUX::Visibility::Visible);
                if (!openIssues.empty())
                {
                    w->issueRefsBtn.Background(WUX::Media::SolidColorBrush{
                        Windows::UI::ColorHelper::FromArgb(issExpanded ? 110 : 36, 34, 197, 94) });
                    WUX::Controls::ToolTipService::SetToolTip(
                        w->issueRefsBtn,
                        winrt::box_value(winrt::hstring{
                            std::to_wstring(openIssues.size()) + L" open issue(s) — click to " + (issExpanded ? L"collapse" : L"expand") }));
                }
            }

            if (!agent.empty())
            {
                const auto visual = getConsoleVisual(agent);
                auto badgeBg = visual.accent;
                badgeBg.A = 64;
                auto badgeBorder = visual.accent;
                badgeBorder.A = 140;
                w->agentBadge.Background(WUX::Media::SolidColorBrush{ badgeBg });
                w->agentBadge.BorderBrush(WUX::Media::SolidColorBrush{ badgeBorder });
                w->agentText.Text(agent);
                w->agentBadge.Visibility(WUX::Visibility::Visible);
            }
            else
            {
                w->agentBadge.Visibility(WUX::Visibility::Collapsed);
            }

            const auto shortModel = AgentSessionEnumerator::FormatShortModelName(liveModel);
            if (!shortModel.empty())
            {
                w->modelText.Text(winrt::hstring{ shortModel });
                w->modelBadge.Visibility(WUX::Visibility::Visible);
            }
            else
            {
                w->modelBadge.Visibility(WUX::Visibility::Collapsed);
            }

            bool showSwarmBadge = !group.empty();
            if (auto page = weakThis.get())
            {
                if (page->_sidebarGroupMode == SidebarGroupMode::BySwarm ||
                    page->_sidebarGroupMode == SidebarGroupMode::BySwarmIssue)
                {
                    showSwarmBadge = false;
                }
            }
            if (showSwarmBadge)
            {
                w->swarmText.Text(group);
                w->swarmBadge.Visibility(WUX::Visibility::Visible);
            }
            else
            {
                w->swarmBadge.Visibility(WUX::Visibility::Collapsed);
            }

            if (!issue.empty())
            {
                w->issueText.Text(issue);
                w->issueBadge.Visibility(WUX::Visibility::Visible);
            }
            else
            {
                w->issueBadge.Visibility(WUX::Visibility::Collapsed);
            }

            if (!liveBranch.empty() || isWorktree)
            {
                std::wstring brLabel;
                if (isWorktree && !wtName.empty())
                {
                    brLabel = L"wt:" + std::wstring{ wtName };
                    if (!liveBranch.empty())
                    {
                        brLabel += L" (" + std::wstring{ liveBranch } + L")";
                    }
                    w->branchBadge.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(62, 245, 158, 11) });
                }
                else
                {
                    brLabel = std::wstring{ liveBranch };
                    w->branchBadge.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(54, 16, 185, 129) });
                }
                w->branchText.Text(winrt::hstring{ brLabel });
                w->branchBadge.Visibility(WUX::Visibility::Visible);
            }
            else
            {
                w->branchBadge.Visibility(WUX::Visibility::Collapsed);
            }

            const auto shortFolder = Tab::FormatShortFolder(folder);
            w->folderText.Text(shortFolder);
            w->folderText.Visibility(shortFolder.empty() ? WUX::Visibility::Collapsed : WUX::Visibility::Visible);

            // Full tooltip with all metadata
            std::wstring tip = std::wstring{ title };
            if (turnState == Tab::AgentTurnState::Working)
            {
                tip += L"\nStatus: Working...";
            }
            else if (turnState == Tab::AgentTurnState::WaitingOnUser)
            {
                tip += L"\nStatus: Waiting on you";
            }
            else if (turnState == Tab::AgentTurnState::Completed)
            {
                tip += L"\nStatus: Completed (ready)";
            }
            if (!agent.empty())
            {
                tip += L"\nAgent: " + std::wstring{ agent };
            }
            if (!liveModel.empty())
            {
                tip += L"\nModel: " + std::wstring{ liveModel };
            }
            if (!group.empty())
            {
                tip += L"\nSwarm / Group: " + std::wstring{ group };
            }
            if (!issue.empty())
            {
                tip += L"\nIssue: " + std::wstring{ issue };
            }
            if (isWorktree && !wtName.empty())
            {
                tip += L"\nWorktree: " + std::wstring{ wtName };
            }
            if (!liveBranch.empty())
            {
                tip += L"\nBranch: " + std::wstring{ liveBranch };
            }
            const int tipTracked = t->GetLiveTrackedChanges();
            const int tipUntracked = t->GetLiveUntrackedChanges();
            if (tipTracked > 0 || tipUntracked > 0)
            {
                tip += L"\nGit Changes: " + std::to_wstring(tipTracked) + L" tracked, " + std::to_wstring(tipUntracked) + L" untracked";
            }
            if (!folder.empty())
            {
                tip += L"\nFolder: " + std::wstring{ folder };
            }
            WUX::Controls::ToolTipService::SetToolTip(w->rootGrid, winrt::box_value(winrt::hstring{ tip }));

            // Color bar + strong tinted background + subtle border (preserve amber bell flash)
            const auto tabColor = t->GetTabColor();
            if (tabColor.has_value())
            {
                const auto c = tabColor.value();
                w->colorBar.Background(WUX::Media::SolidColorBrush{ c });
                if (w->bellFlashTicks == 0)
                {
                    if (hasBell)
                    {
                        w->rootGrid.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(72, 251, 191, 36) });
                        w->rootGrid.BorderBrush(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(200, 251, 191, 36) });
                    }
                    else
                    {
                        auto bgColor = c;
                        bgColor.A = 75;
                        w->rootGrid.Background(WUX::Media::SolidColorBrush{ bgColor });
                        auto borderColor = c;
                        borderColor.A = 125;
                        w->rootGrid.BorderBrush(WUX::Media::SolidColorBrush{ borderColor });
                    }
                }
            }
            else
            {
                const auto transparent = WUX::Media::SolidColorBrush{ Windows::UI::Colors::Transparent() };
                w->colorBar.Background(transparent);
                if (w->bellFlashTicks == 0)
                {
                    if (hasBell)
                    {
                        w->rootGrid.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(60, 251, 191, 36) });
                        w->rootGrid.BorderBrush(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(190, 251, 191, 36) });
                    }
                    else
                    {
                        w->rootGrid.Background(transparent);
                        w->rootGrid.BorderBrush(transparent);
                    }
                }
            }
        };

        // Initial spinner state
        {
            const auto status = tabImpl->TabStatus();
            if (status.IsProgressRingActive())
            {
                spinner.IsActive(true);
                spinner.IsIndeterminate(status.IsProgressRingIndeterminate());
                spinner.Visibility(WUX::Visibility::Visible);
            }
        }

        // Double-click opens Rename & Metadata dialog
        grid.DoubleTapped([weakThis, weakTab](auto&&, const WUX::Input::DoubleTappedRoutedEventArgs& e) {
            if (auto page = weakThis.get())
            {
                if (auto t = weakTab.get())
                {
                    page->_ShowTabRenameMetadataDialog(t);
                    e.Handled(true);
                }
            }
        });

        // Close handler captures weakTab directly (no linear scan)
        closeBtn.Click([weakThis, weakTab](auto&&, auto&&) {
            auto page = weakThis.get();
            auto t = weakTab.get();
            if (page && t)
            {
                page->_HandleCloseTabRequested(*t);
            }
        });

        // Right-click context menu — every action targets the clicked tab
        auto contextMenu = WUX::Controls::MenuFlyout();

        auto renameItem = WUX::Controls::MenuFlyoutItem();
        renameItem.Text(L"Rename & Metadata...");
        WUX::Controls::FontIcon renameIcon;
        renameIcon.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
        renameIcon.Glyph(L"\xE8AC");
        renameItem.Icon(renameIcon);
        renameItem.Click([weakThis, weakTab](auto&&, auto&&) {
            if (auto page = weakThis.get())
            {
                if (auto t = weakTab.get())
                {
                    page->_ShowTabRenameMetadataDialog(t);
                }
            }
        });
        contextMenu.Items().Append(renameItem);

        auto colorMenuItem = WUX::Controls::MenuFlyoutItem();
        colorMenuItem.Text(L"Set Tab Color...");
        WUX::Controls::FontIcon colorIcon;
        colorIcon.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
        colorIcon.Glyph(L"\xE790");
        colorMenuItem.Icon(colorIcon);
        colorMenuItem.Click([weakThis, weakTab, w](auto&&, auto&&) {
            if (auto page = weakThis.get())
            {
                if (auto t = weakTab.get())
                {
                    if (!page->_tabColorPicker)
                    {
                        page->_tabColorPicker = winrt::make<ColorPickupFlyout>();
                    }
                    t->AttachColorPicker(page->_tabColorPicker, w->rootGrid);
                }
            }
        });
        contextMenu.Items().Append(colorMenuItem);

        auto moveUpItem = WUX::Controls::MenuFlyoutItem();
        moveUpItem.Text(L"Move Up");
        WUX::Controls::FontIcon upIcon;
        upIcon.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
        upIcon.Glyph(L"\xE74A");
        moveUpItem.Icon(upIcon);
        moveUpItem.Click([weakThis, weakTab](auto&&, auto&&) {
            if (auto page = weakThis.get())
            {
                if (auto t = weakTab.get())
                {
                    page->_MoveTabInSidebar(t, -1);
                }
            }
        });
        contextMenu.Items().Append(moveUpItem);

        auto moveDownItem = WUX::Controls::MenuFlyoutItem();
        moveDownItem.Text(L"Move Down");
        WUX::Controls::FontIcon downIcon;
        downIcon.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
        downIcon.Glyph(L"\xE74B");
        moveDownItem.Icon(downIcon);
        moveDownItem.Click([weakThis, weakTab](auto&&, auto&&) {
            if (auto page = weakThis.get())
            {
                if (auto t = weakTab.get())
                {
                    page->_MoveTabInSidebar(t, +1);
                }
            }
        });
        contextMenu.Items().Append(moveDownItem);

        auto duplicateItem = WUX::Controls::MenuFlyoutItem();
        duplicateItem.Text(L"Duplicate Tab");
        WUX::Controls::FontIcon dupIcon;
        dupIcon.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
        dupIcon.Glyph(L"\xF5ED");
        duplicateItem.Icon(dupIcon);
        duplicateItem.Click([weakThis, weakTab](auto&&, auto&&) {
            if (auto page = weakThis.get())
            {
                if (auto t = weakTab.get())
                {
                    page->_DuplicateTab(*t);
                }
            }
        });
        contextMenu.Items().Append(duplicateItem);

        auto adoptItem = WUX::Controls::MenuFlyoutItem();
        adoptItem.Text(L"Adopt as Managed Agent");
        WUX::Controls::FontIcon adoptIcon;
        adoptIcon.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
        adoptIcon.Glyph(L"\xE99A");
        adoptItem.Icon(adoptIcon);
        adoptItem.Click([weakThis, weakTab](auto&&, auto&&) {
            if (auto page = weakThis.get())
            {
                if (auto t = weakTab.get())
                {
                    t->SetManagedAgent(true);
                    page->_SaveManagedAgentsManifest();
                    page->_PollLiveTelemetry();
                }
            }
        });
        contextMenu.Items().Append(adoptItem);

        auto detachItem = WUX::Controls::MenuFlyoutItem();
        detachItem.Text(L"Detach from Managed Restore");
        WUX::Controls::FontIcon detachIcon;
        detachIcon.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
        detachIcon.Glyph(L"\xE8CD");
        detachItem.Icon(detachIcon);
        detachItem.Click([weakThis, weakTab](auto&&, auto&&) {
            if (auto page = weakThis.get())
            {
                if (auto t = weakTab.get())
                {
                    t->SetManagedAgent(false);
                    page->_SaveManagedAgentsManifest();
                }
            }
        });
        contextMenu.Items().Append(detachItem);

        contextMenu.Opening([weakTab, adoptItem, detachItem](auto&&, auto&&) {
            if (auto t = weakTab.get())
            {
                const bool m = t->IsManagedAgent();
                adoptItem.Visibility(m ? WUX::Visibility::Collapsed : WUX::Visibility::Visible);
                detachItem.Visibility(m ? WUX::Visibility::Visible : WUX::Visibility::Collapsed);
            }
        });

        contextMenu.Items().Append(WUX::Controls::MenuFlyoutSeparator());

        auto terminateCleanupItem = WUX::Controls::MenuFlyoutItem();
        terminateCleanupItem.Text(L"Terminate & Cleanup Worktree...");
        WUX::Controls::FontIcon terminateCleanupIcon;
        terminateCleanupIcon.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
        terminateCleanupIcon.Glyph(L"\xE74D");
        terminateCleanupItem.Icon(terminateCleanupIcon);
        terminateCleanupItem.Click([weakThis, weakTab](auto&&, auto&&) {
            if (auto page = weakThis.get())
            {
                if (auto t = weakTab.get())
                {
                    page->_ShowTerminateAndCleanupOverlay(t);
                }
            }
        });
        contextMenu.Items().Append(terminateCleanupItem);

        auto closeItem = WUX::Controls::MenuFlyoutItem();
        closeItem.Text(L"Close Tab");
        WUX::Controls::FontIcon closeIcon;
        closeIcon.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
        closeIcon.Glyph(L"\xE711");
        closeItem.Icon(closeIcon);
        closeItem.Click([weakThis, weakTab](auto&&, auto&&) {
            if (auto page = weakThis.get())
            {
                if (auto t = weakTab.get())
                {
                    page->_HandleCloseTabRequested(*t);
                }
            }
        });
        contextMenu.Items().Append(closeItem);

        grid.ContextFlyout(contextMenu);

        // Drag-and-drop between swarms
        grid.CanDrag(true);
        grid.AllowDrop(true);
        grid.DragStarting([weakThis, weakTab](auto&&, const WUX::DragStartingEventArgs& args) {
            auto p = weakThis.get();
            auto t = weakTab.get();
            if (p && t && (p->_sidebarGroupMode == SidebarGroupMode::BySwarm || p->_sidebarGroupMode == SidebarGroupMode::BySwarmIssue))
            {
                p->_draggedSidebarTab = weakTab;
                args.Data().RequestedOperation(Windows::ApplicationModel::DataTransfer::DataPackageOperation::Move);
                args.Data().SetText(t->GetTabText());
            }
            else
            {
                args.Cancel(true);
            }
        });
        grid.DropCompleted([weakThis](auto&&, auto&&) {
            if (auto p = weakThis.get())
            {
                p->_draggedSidebarTab = nullptr;
            }
        });
        grid.DragOver([weakThis, weakTab](auto&&, WUX::DragEventArgs const& args) {
            auto p = weakThis.get();
            auto t = weakTab.get();
            if (!p || !t || (p->_sidebarGroupMode != SidebarGroupMode::BySwarm && p->_sidebarGroupMode != SidebarGroupMode::BySwarmIssue))
            {
                return;
            }
            auto dragged = p->_draggedSidebarTab.get();
            if (dragged && dragged.get() != t.get())
            {
                args.AcceptedOperation(Windows::ApplicationModel::DataTransfer::DataPackageOperation::Move);
                const std::wstring dest{ t->GetGroupName() };
                args.DragUIOverride().Caption(winrt::hstring{ L"Move to " + (dest.empty() ? L"Ungrouped" : dest) });
                args.Handled(true);
            }
        });
        grid.Drop([weakThis, weakTab](auto&&, WUX::DragEventArgs const& args) {
            auto p = weakThis.get();
            auto t = weakTab.get();
            if (!p || !t || (p->_sidebarGroupMode != SidebarGroupMode::BySwarm && p->_sidebarGroupMode != SidebarGroupMode::BySwarmIssue))
            {
                return;
            }
            if (auto dragged = p->_draggedSidebarTab.get(); dragged && dragged.get() != t.get())
            {
                p->_MoveTabToSwarm(dragged, std::wstring{ t->GetGroupName() });
                p->_draggedSidebarTab = nullptr;
                args.Handled(true);
            }
        });

        // Register entry and rebuild accordion/grouped sidebar
        _verticalTabEntries.push_back(VerticalTabEntry{ weakTab, grid, refreshVisuals });
        _RebuildVerticalTabSidebar();

        auto refreshCurrentIndent = [weakThis, weakTab, refreshVisuals]() {
            bool indented = false;
            if (auto page = weakThis.get())
            {
                indented = (page->_sidebarGroupMode != SidebarGroupMode::Flat);
            }
            refreshVisuals(indented);
        };

        // Subscribe directly to tab events
        tabImpl->TabColorChanged([refreshCurrentIndent]() {
            refreshCurrentIndent();
        });
        tabImpl->TabMetadataChanged([weakThis, refreshCurrentIndent]() {
            refreshCurrentIndent();
            if (auto page = weakThis.get())
            {
                if (!page->_rebuildingSidebar)
                {
                    page->_RebuildVerticalTabSidebar();
                }
            }
        });
        tabImpl->TabGitHubRefsChanged([weakThis]() {
            if (auto page = weakThis.get())
            {
                if (!page->_rebuildingSidebar)
                {
                    page->_RebuildVerticalTabSidebar();
                }
            }
        });
        tab.PropertyChanged([refreshCurrentIndent](auto&&, const WUX::Data::PropertyChangedEventArgs& args) {
            if (args.PropertyName() == L"Title")
            {
                // Update title text and tooltip in-place only — never rebuild/clear the ListView
                // on dynamic terminal title ticks (avoids flashing during agent spinners).
                refreshCurrentIndent();
            }
        });

        auto triggerBellFlash = [weakThis, w, refreshCurrentIndent]() {
            if (auto page = weakThis.get())
            {
                page->_FlashSidebarForBell();
            }
            w->bellIcon.Visibility(WUX::Visibility::Visible);
            w->bellFlashTicks = 6;
            w->rootGrid.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(145, 251, 191, 36) });
            w->rootGrid.BorderBrush(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(255, 251, 191, 36) });
            if (!w->bellFlashTimer)
            {
                w->bellFlashTimer = WUX::DispatcherTimer();
                w->bellFlashTimer.Interval(std::chrono::milliseconds(220));
                w->bellFlashTimer.Tick([w, refreshCurrentIndent](auto&&, auto&&) {
                    if (w->bellFlashTicks > 0)
                    {
                        --w->bellFlashTicks;
                    }
                    if (w->bellFlashTicks == 0)
                    {
                        w->bellFlashTimer.Stop();
                        refreshCurrentIndent();
                        return;
                    }
                    const bool bright = (w->bellFlashTicks % 2) == 0;
                    w->rootGrid.Background(WUX::Media::SolidColorBrush{
                        Windows::UI::ColorHelper::FromArgb(bright ? 145 : 40, 251, 191, 36) });
                    w->rootGrid.BorderBrush(WUX::Media::SolidColorBrush{
                        Windows::UI::ColorHelper::FromArgb(bright ? 255 : 140, 251, 191, 36) });
                });
            }
            w->bellFlashTimer.Start();
        };

        tabImpl->TabRaiseVisualBell([triggerBellFlash]() {
            triggerBellFlash();
        });

        auto status = tabImpl->TabStatus();
        status.PropertyChanged([weakTab, w, refreshCurrentIndent, triggerBellFlash](auto&&, const WUX::Data::PropertyChangedEventArgs& args) {
            auto t = weakTab.get();
            if (!t)
            {
                return;
            }
            const auto propName = args.PropertyName();
            if (propName == L"IsProgressRingActive" || propName == L"IsProgressRingIndeterminate")
            {
                refreshCurrentIndent();
            }
            else if (propName == L"TabColorIndicator")
            {
                refreshCurrentIndent();
            }
            else if (propName == L"BellIndicator")
            {
                if (t->TabStatus().BellIndicator())
                {
                    triggerBellFlash();
                }
                else
                {
                    w->bellFlashTicks = 0;
                    if (w->bellFlashTimer)
                    {
                        w->bellFlashTimer.Stop();
                    }
                    refreshCurrentIndent();
                }
            }
        });
    }

    void TerminalPage::_FlashSidebarForBell()
    {
        auto sidebar = this->VerticalTabSidebar();
        if (!sidebar)
        {
            return;
        }
        _sidebarBellFlashTicks = 4;
        sidebar.BorderThickness(WUX::ThicknessHelper::FromUniformLength(2));
        sidebar.BorderBrush(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(255, 251, 191, 36) });

        if (!_sidebarBellFlashTimer)
        {
            _sidebarBellFlashTimer = WUX::DispatcherTimer();
            _sidebarBellFlashTimer.Interval(std::chrono::milliseconds(220));
            auto weakThis = get_weak();
            _sidebarBellFlashTimer.Tick([weakThis](auto&&, auto&&) {
                auto p = weakThis.get();
                if (!p)
                {
                    return;
                }
                auto sb = p->VerticalTabSidebar();
                if (!sb)
                {
                    p->_sidebarBellFlashTimer.Stop();
                    return;
                }
                if (p->_sidebarBellFlashTicks > 0)
                {
                    --p->_sidebarBellFlashTicks;
                }
                if (p->_sidebarBellFlashTicks == 0)
                {
                    p->_sidebarBellFlashTimer.Stop();
                    sb.BorderThickness(WUX::ThicknessHelper::FromUniformLength(0));
                    sb.BorderBrush(WUX::Media::SolidColorBrush{ Windows::UI::Colors::Transparent() });
                    return;
                }
                const bool bright = (p->_sidebarBellFlashTicks % 2) == 0;
                sb.BorderBrush(WUX::Media::SolidColorBrush{
                    Windows::UI::ColorHelper::FromArgb(bright ? 255 : 90, 251, 191, 36) });
            });
        }
        _sidebarBellFlashTimer.Start();
    }

    namespace
    {
        std::filesystem::path getManagedAgentsConfigPath()
        {
            try
            {
                const auto localFolder = Windows::Storage::ApplicationData::Current().LocalFolder().Path();
                return std::filesystem::path{ std::wstring_view{ localFolder } } / L"managed-agents.cfg";
            }
            catch (...)
            {
                wchar_t* lad = nullptr;
                size_t len = 0;
                if (_wdupenv_s(&lad, &len, L"LOCALAPPDATA") == 0 && lad)
                {
                    std::filesystem::path p = std::filesystem::path(lad) / L"TabbedTerminal" / L"managed-agents.cfg";
                    std::free(lad);
                    return p;
                }
                return {};
            }
        }
        std::wstring escapeManifestField(std::wstring_view raw)
        {
            std::wstring out;
            out.reserve(raw.size() + 8);
            for (const wchar_t ch : raw)
            {
                if (ch == L'\\') out += L"\\\\";
                else if (ch == L'\t') out += L"\\t";
                else if (ch == L'\n') out += L"\\n";
                else if (ch == L'\r') out += L"\\r";
                else out.push_back(ch);
            }
            return out;
        }

        std::wstring unescapeManifestField(std::wstring_view raw)
        {
            std::wstring out;
            out.reserve(raw.size());
            for (size_t i = 0; i < raw.size(); ++i)
            {
                if (raw[i] == L'\\' && i + 1 < raw.size())
                {
                    const wchar_t n = raw[++i];
                    if (n == L't') out.push_back(L'\t');
                    else if (n == L'n') out.push_back(L'\n');
                    else if (n == L'r') out.push_back(L'\r');
                    else out.push_back(n);
                }
                else
                {
                    out.push_back(raw[i]);
                }
            }
            return out;
        }
    }

    void TerminalPage::_LoadManagedAgentsManifest()
    {
        if (_managedManifestLoaded)
        {
            return;
        }
        _managedManifestLoaded = true;
        _pendingManagedRestores.clear();
        try
        {
            const auto path = getManagedAgentsConfigPath();
            if (path.empty() || !std::filesystem::exists(path))
            {
                return;
            }
            std::wifstream in(path);
            std::wstring line;
            while (std::getline(in, line))
            {
                if (!line.empty() && line.back() == L'\r') line.pop_back();
                std::vector<std::wstring> cols;
                size_t pos = 0;
                while (true)
                {
                    const auto tabPos = line.find(L'\t', pos);
                    if (tabPos == std::wstring::npos)
                    {
                        cols.push_back(unescapeManifestField(line.substr(pos)));
                        break;
                    }
                    cols.push_back(unescapeManifestField(line.substr(pos, tabPos - pos)));
                    pos = tabPos + 1;
                }
                if (cols.size() < 9) continue;
                ManagedAgentRecord rec{};
                rec.tabIndex = static_cast<uint32_t>(_wtoi(cols[0].c_str()));
                rec.agentShort = cols[1];
                rec.sessionId = cols[2];
                rec.yolo = (cols[3] == L"1");
                rec.worktreePath = cols[4];
                rec.repoSlug = cols[5];
                rec.issue = cols[6];
                rec.swarmGroup = cols[7];
                rec.customTitle = cols[8];
                if (!rec.agentShort.empty())
                {
                    _pendingManagedRestores.push_back(std::move(rec));
                }
            }
        }
        catch (...) {}
    }

    void TerminalPage::_SaveManagedAgentsManifest() const
    {
        try
        {
            const auto path = getManagedAgentsConfigPath();
            if (path.empty()) return;
            std::error_code ec;
            std::filesystem::create_directories(path.parent_path(), ec);
            std::wofstream out(path, std::ios::trunc);
            if (!out.is_open()) return;
            for (uint32_t i = 0; i < _tabs.Size(); ++i)
            {
                auto t = _GetTabImpl(_tabs.GetAt(i));
                if (!t || !t->IsManagedAgent()) continue;
                const std::wstring agent = t->GetBoundAgentShort().empty()
                                               ? std::wstring{ t->GetEffectiveAgentCommand() }
                                               : t->GetBoundAgentShort();
                if (agent.empty()) continue;
                const std::wstring folder = !t->GetWorkingFolderOverride().empty()
                                                ? std::wstring{ t->GetWorkingFolderOverride() }
                                                : (!t->GetLiveWorkingFolder().empty()
                                                       ? std::wstring{ t->GetLiveWorkingFolder() }
                                                       : std::wstring{ t->GetEffectiveWorkingFolder() });
                out << i << L"\t"
                    << escapeManifestField(agent) << L"\t"
                    << escapeManifestField(t->GetBoundSessionId()) << L"\t"
                    << (t->GetBoundSessionYolo() ? L"1" : L"0") << L"\t"
                    << escapeManifestField(folder) << L"\t"
                    << escapeManifestField(t->GetLiveRepoSlug()) << L"\t"
                    << escapeManifestField(std::wstring{ t->GetWorkingIssue() }) << L"\t"
                    << escapeManifestField(std::wstring{ t->GetGroupName() }) << L"\t"
                    << escapeManifestField(std::wstring{ t->GetTabText() }) << L"\n";
            }
        }
        catch (...) {}
    }

    void TerminalPage::_ApplyPendingManagedRestores()
    {
        _LoadManagedAgentsManifest();
        if (_pendingManagedRestores.empty() || _tabs.Size() == 0)
        {
            return;
        }
        std::unordered_set<uint32_t> matchedTabs;
        bool anyApplied = false;
        for (const auto& rec : _pendingManagedRestores)
        {
            winrt::com_ptr<Tab> target{ nullptr };
            // 1. Exact session ID match in tab commandline
            if (!rec.sessionId.empty())
            {
                const auto wantLow = AgentSessionEnumerator::detail::ToLowerW(rec.sessionId);
                for (uint32_t i = 0; i < _tabs.Size(); ++i)
                {
                    if (matchedTabs.count(i)) continue;
                    auto t = _GetTabImpl(_tabs.GetAt(i));
                    if (!t) continue;
                    if (const auto ctrl = t->GetActiveTerminalControl())
                    {
                        if (const auto st = ctrl.Settings())
                        {
                            const auto cmdLow = AgentSessionEnumerator::detail::ToLowerW(std::wstring{ st.Commandline() });
                            if (cmdLow.find(wantLow) != std::wstring::npos)
                            {
                                target = t;
                                matchedTabs.insert(i);
                                break;
                            }
                        }
                    }
                }
            }
            // 2. Fallback to tabIndex if agent matches
            if (!target && rec.tabIndex < _tabs.Size() && !matchedTabs.count(rec.tabIndex))
            {
                auto t = _GetTabImpl(_tabs.GetAt(rec.tabIndex));
                if (t)
                {
                    const auto effLow = AgentSessionEnumerator::detail::ToLowerW(std::wstring{ t->GetEffectiveAgentCommand() });
                    if (effLow.find(AgentSessionEnumerator::detail::ToLowerW(rec.agentShort)) != std::wstring::npos)
                    {
                        target = t;
                        matchedTabs.insert(rec.tabIndex);
                    }
                }
            }
            if (!target) continue;
            target->SetManagedAgent(true);
            target->SetBoundAgentSession(rec.agentShort, rec.sessionId, rec.yolo);
            target->SetTabMetadata(winrt::hstring{ rec.issue },
                                   winrt::hstring{ rec.worktreePath },
                                   winrt::hstring{ rec.agentShort },
                                   winrt::hstring{ rec.swarmGroup });
            if (!rec.customTitle.empty())
            {
                target->SetTabText(winrt::hstring{ rec.customTitle });
            }
            if (!rec.repoSlug.empty() || !rec.worktreePath.empty())
            {
                target->UpdateLiveTelemetry({}, {}, false, {}, rec.worktreePath, rec.repoSlug);
            }
            anyApplied = true;
        }
        _pendingManagedRestores.clear();
        if (anyApplied)
        {
            _RebuildVerticalTabSidebar();
        }
    }

    void TerminalPage::_ScheduleStartupTelemetrySettle()
    {
        if (_startupSettled)
        {
            _StartLiveTelemetryTimer();
            return;
        }
        if (!_startupSettleTimer)
        {
            _startupSettleTimer = WUX::DispatcherTimer();
            _startupSettleTimer.Interval(std::chrono::seconds(6));
            auto weakThis = get_weak();
            _startupSettleTimer.Tick([weakThis](auto&&, auto&&) {
                auto p = weakThis.get();
                if (!p) return;
                p->_startupSettleTimer.Stop();
                p->_startupSettled = true;
                p->_ApplyPendingManagedRestores();
                Tab::SetGitHubRefCaptureEnabled(true);
                p->_PollLiveTelemetry();
                p->_StartLiveTelemetryTimer();
            });
        }
        _startupSettleTimer.Stop();
        _startupSettleTimer.Start();
    }

    void TerminalPage::_StartLiveTelemetryTimer()
    {
        if (_liveTelemetryTimer)
        {
            return;
        }
        _liveTelemetryTimer = WUX::DispatcherTimer();
        _liveTelemetryTimer.Interval(std::chrono::seconds(2));
        auto weakThis = get_weak();
        _liveTelemetryTimer.Tick([weakThis](auto&&, auto&&) {
            if (auto p = weakThis.get())
            {
                p->_PollLiveTelemetry();
            }
        });
        _liveTelemetryTimer.Start();
    }

    void TerminalPage::_PollLiveTelemetry()
    {
        if (_tabs.Size() == 0 || _liveTelemetryInFlight->exchange(true))
        {
            return;
        }

        auto normalizeAgentShortLocal = [](std::wstring_view raw) -> std::wstring {
            const auto lower = AgentSessionEnumerator::detail::ToLowerW(raw);
            if (lower == L"grok" || lower.find(L"grok") != std::wstring::npos) return L"grok";
            if (lower == L"agy" || lower.find(L"antigravity") != std::wstring::npos) return L"agy";
            if (lower == L"opencode" || lower.find(L"opencode") != std::wstring::npos) return L"opencode";
            if (lower == L"codex" || lower.find(L"codex") != std::wstring::npos) return L"codex";
            if (lower == L"copilot" || lower.find(L"copilot") != std::wstring::npos) return L"copilot";
            if (lower == L"claude" || lower.find(L"claude") != std::wstring::npos) return L"claude";
            return {};
        };

        struct TabSnapshot
        {
            winrt::weak_ref<Tab> weakTab;
            std::wstring agentShort;
            std::wstring boundId;
            std::wstring cmdline;
            std::wstring folder;
            std::wstring issue;
            std::wstring title;
            std::wstring customTitle;
            bool hasFolderOverride{ false };
            bool isManaged{ false };
            int64_t procStartEpoch{ 0 };
        };

        struct TabTelemetryUpdate
        {
            winrt::weak_ref<Tab> weakTab;
            std::wstring resolvedAgent;
            std::wstring resolvedSessionId;
            bool forceRebind{ false };
            std::wstring model;
            std::wstring gitBranch;
            std::wstring worktreeName;
            bool isWorktree{ false };
            std::wstring liveFolder;
            std::wstring repoSlug;
            bool isAgent{ false };
            AgentSessionEnumerator::AgentTurnState dbTurnState{ AgentSessionEnumerator::AgentTurnState::Unknown };
            bool hasGitStatus{ false };
            int trackedChanges{ 0 };
            int untrackedChanges{ 0 };
            std::vector<Tab::TabGitFileChange> changedFiles;
        };

        std::vector<TabSnapshot> snaps;
        snaps.reserve(_tabs.Size());
        bool anyAgent = false;

        for (auto tab : _tabs)
        {
            auto t = _GetTabImpl(tab);
            if (!t) continue;
            TabSnapshot s{};
            s.weakTab = t->get_weak();
            s.agentShort = t->GetBoundAgentShort();
            s.boundId = t->GetBoundSessionId();
            if (const auto pane = t->GetActivePane())
            {
                if (const auto ctrl = pane->GetTerminalControl())
                {
                    if (const auto st = ctrl.Settings())
                    {
                        s.cmdline = std::wstring{ st.Commandline() };
                    }
                    if (const auto conn = ctrl.Connection())
                    {
                        if (const auto pty = conn.try_as<winrt::Microsoft::Terminal::TerminalConnection::ConptyConnection>())
                        {
                            const uint64_t procHandle = pty.RootProcessHandle();
                            if (procHandle != 0)
                            {
                                FILETIME ftCreate{}, ftExit{}, ftKernel{}, ftUser{};
                                if (GetProcessTimes(reinterpret_cast<HANDLE>(procHandle), &ftCreate, &ftExit, &ftKernel, &ftUser))
                                {
                                    ULARGE_INTEGER ui{};
                                    ui.LowPart = ftCreate.dwLowDateTime;
                                    ui.HighPart = ftCreate.dwHighDateTime;
                                    constexpr uint64_t kWinToUnix100ns = 116444736000000000ULL;
                                    if (ui.QuadPart > kWinToUnix100ns)
                                    {
                                        s.procStartEpoch = static_cast<int64_t>((ui.QuadPart - kWinToUnix100ns) / 10000000ULL);
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if (s.agentShort.empty())
            {
                s.agentShort = normalizeAgentShortLocal(t->GetEffectiveAgentCommand());
            }
            if (s.agentShort.empty())
            {
                s.agentShort = normalizeAgentShortLocal(s.cmdline);
            }
            if (!s.agentShort.empty())
            {
                anyAgent = true;
                if (s.boundId.empty())
                {
                    s.boundId = AgentSessionEnumerator::ExtractSessionIdFromCommandline(s.agentShort, s.cmdline);
                }
            }
            s.folder = std::wstring{ t->GetEffectiveWorkingFolder() };
            s.issue = std::wstring{ t->GetWorkingIssue() };
            s.title = std::wstring{ t->Title() };
            s.customTitle = std::wstring{ t->GetTabText() };
            s.hasFolderOverride = !t->GetWorkingFolderOverride().empty();
            s.isManaged = t->IsManagedAgent();
            snaps.push_back(std::move(s));
        }

        auto inFlight = _liveTelemetryInFlight;
        auto weakThis = get_weak();
        auto dispatcher = Dispatcher();

        std::thread([weakThis, dispatcher, inFlight, snaps = std::move(snaps), anyAgent]() mutable {
            auto resetFlag = wil::scope_exit([inFlight]() {
                inFlight->store(false);
            });

            std::vector<AgentSessionEnumerator::AgentSessionInfo> sessions;
            if (anyAgent)
            {
                sessions = AgentSessionEnumerator::EnumerateAll();
            }

            std::unordered_set<std::wstring> claimed;
            std::vector<TabTelemetryUpdate> updates;
            updates.reserve(snaps.size());

            auto titleMatchesCand = [](std::wstring_view rawTabTitle, std::wstring_view candTitleLow) -> bool {
                const auto norm = AgentSessionEnumerator::detail::ToLowerW(
                    AgentSessionEnumerator::NormalizeLiveAgentTitle(rawTabTitle));
                if (norm.empty() || candTitleLow.empty())
                {
                    return false;
                }
                static constexpr std::wstring_view kGeneric[] = {
                    L"grok", L"antigravity", L"opencode", L"codex", L"copilot",
                    L"claude", L"claude code", L"windows powershell", L"powershell",
                    L"pwsh", L"command prompt", L"cmd", L"smoofos", L"tabbedterminal",
                    L"smoofos-grok", L"web", L"chatgpt", L"github", L"pios",
                };
                for (const auto g : kGeneric)
                {
                    if (norm == g) return false;
                }
                const bool hasIssueNum = (norm.find(L'#') != std::wstring::npos);
                if (!hasIssueNum && norm.size() < 8)
                {
                    return false;
                }
                return candTitleLow.find(norm) != std::wstring::npos ||
                       norm.find(candTitleLow) != std::wstring::npos;
            };

            for (const auto& s : snaps)
            {
                TabTelemetryUpdate u{};
                u.weakTab = s.weakTab;
                u.liveFolder = s.folder;
                u.isAgent = !s.agentShort.empty();

                if (s.isManaged && !s.agentShort.empty() && !sessions.empty())
                {
                    const auto effFolder = AgentSessionEnumerator::detail::CleanPath(s.folder);
                    const auto effFolderLow = AgentSessionEnumerator::detail::ToLowerW(effFolder);
                    const auto effLeafLow = AgentSessionEnumerator::detail::ToLowerW(AgentSessionEnumerator::detail::ShortFolderName(effFolder));
                    const auto issueLow = AgentSessionEnumerator::detail::ToLowerW(s.issue);

                    const AgentSessionEnumerator::AgentSessionInfo* matched = nullptr;
                    bool boundDuplicate = false;
                    if (!s.boundId.empty())
                    {
                        const auto wantId = AgentSessionEnumerator::detail::ToLowerW(s.boundId);
                        if (claimed.find(wantId) != claimed.end())
                        {
                            boundDuplicate = true;
                        }
                        else
                        {
                            for (const auto& cand : sessions)
                            {
                                if (AgentSessionEnumerator::detail::ToLowerW(cand.id) == wantId)
                                {
                                    matched = &cand;
                                    claimed.insert(wantId);
                                    break;
                                }
                            }
                            if (matched)
                            {
                                const auto mTitleLow = AgentSessionEnumerator::detail::ToLowerW(matched->title);
                                const auto mIssueLow = AgentSessionEnumerator::detail::ToLowerW(matched->issueHint);
                                const bool curMatches = (!issueLow.empty() && (mIssueLow == issueLow || mTitleLow.find(issueLow) != std::wstring::npos)) ||
                                                        titleMatchesCand(s.customTitle, mTitleLow) ||
                                                        titleMatchesCand(s.title, mTitleLow);
                                if (!curMatches)
                                {
                                    for (const auto& cand : sessions)
                                    {
                                        if (AgentSessionEnumerator::detail::ToLowerW(cand.agentShort) != s.agentShort) continue;
                                        const auto cidLow = AgentSessionEnumerator::detail::ToLowerW(cand.id);
                                        if (claimed.find(cidLow) != claimed.end()) continue;
                                        const auto cTitleLow = AgentSessionEnumerator::detail::ToLowerW(cand.title);
                                        const auto cIssueLow = AgentSessionEnumerator::detail::ToLowerW(cand.issueHint);
                                        if ((!issueLow.empty() && (cIssueLow == issueLow || cTitleLow.find(issueLow) != std::wstring::npos)) ||
                                            titleMatchesCand(s.customTitle, cTitleLow) ||
                                            titleMatchesCand(s.title, cTitleLow))
                                        {
                                            claimed.erase(wantId);
                                            claimed.insert(cidLow);
                                            matched = &cand;
                                            u.resolvedAgent = s.agentShort;
                                            u.resolvedSessionId = cand.id;
                                            u.forceRebind = true;
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    if (!matched)
                    {
                        int bestScore = -1;
                        for (const auto& cand : sessions)
                        {
                            if (AgentSessionEnumerator::detail::ToLowerW(cand.agentShort) != s.agentShort) continue;
                            const auto idLow = AgentSessionEnumerator::detail::ToLowerW(cand.id);
                            if (claimed.find(idLow) != claimed.end()) continue;

                            int score = 0;
                            const auto cTitleLow = AgentSessionEnumerator::detail::ToLowerW(cand.title);
                            const auto cIssueLow = AgentSessionEnumerator::detail::ToLowerW(cand.issueHint);
                            const auto cDirLow = AgentSessionEnumerator::detail::ToLowerW(AgentSessionEnumerator::detail::CleanPath(cand.workingDir));
                            const auto cSrcWsLow = AgentSessionEnumerator::detail::ToLowerW(AgentSessionEnumerator::detail::CleanPath(cand.sourceWorkspaceDir));
                            const auto cLeafLow = AgentSessionEnumerator::detail::ToLowerW(AgentSessionEnumerator::detail::ShortFolderName(cand.workingDir));

                            if (!issueLow.empty() && (cIssueLow == issueLow || cTitleLow.find(issueLow) != std::wstring::npos))
                            {
                                score += 1000;
                            }
                            if (titleMatchesCand(s.customTitle, cTitleLow) || titleMatchesCand(s.title, cTitleLow))
                            {
                                score += 600;
                            }
                            if (!effFolderLow.empty())
                            {
                                if (!cDirLow.empty() && cDirLow == effFolderLow) score += 400;
                                else if (!cSrcWsLow.empty() && cSrcWsLow == effFolderLow) score += 300;
                                else if (!effLeafLow.empty() && effLeafLow.size() >= 4 && cDirLow.find(effLeafLow) != std::wstring::npos) score += 250;
                                else if (!effLeafLow.empty() && cLeafLow == effLeafLow) score += 200;
                            }
                            if (s.procStartEpoch > 0 && cand.sortEpochSeconds >= s.procStartEpoch - 15)
                            {
                                score += 300;
                            }
                            if (score > bestScore)
                            {
                                bestScore = score;
                                matched = &cand;
                            }
                        }
                        if (matched && bestScore >= 200)
                        {
                            claimed.insert(AgentSessionEnumerator::detail::ToLowerW(matched->id));
                            u.resolvedAgent = s.agentShort;
                            u.resolvedSessionId = matched->id;
                            u.forceRebind = boundDuplicate;
                        }
                        else
                        {
                            matched = nullptr;
                        }
                    }

                    if (matched)
                    {
                        u.model = matched->model;
                        u.gitBranch = matched->gitBranch;
                        u.dbTurnState = matched->turnState;
                        if (!matched->workingDir.empty())
                        {
                            const auto curGit = AgentSessionEnumerator::ReadGitCheckoutInfo(u.liveFolder);
                            const bool curIsGit = (!curGit.branch.empty() || curGit.isWorktree);
                            if (u.liveFolder.empty() || !curIsGit)
                            {
                                u.liveFolder = matched->workingDir;
                            }
                            else
                            {
                                const auto candGit = AgentSessionEnumerator::ReadGitCheckoutInfo(matched->workingDir);
                                const bool sameRepo = curGit.repoSlug.empty() || candGit.repoSlug.empty() ||
                                                      (AgentSessionEnumerator::detail::ToLowerW(curGit.repoSlug) ==
                                                       AgentSessionEnumerator::detail::ToLowerW(candGit.repoSlug));
                                if (candGit.isWorktree && sameRepo)
                                {
                                    u.liveFolder = matched->workingDir;
                                }
                            }
                        }
                    }
                }

                // If the tab has an issue label and is still pointing at a main repo,
                // auto-detect its active worktree under <repo>/.git/worktrees/*
                if (!s.hasFolderOverride && !s.issue.empty())
                {
                    const auto preGit = AgentSessionEnumerator::ReadGitCheckoutInfo(u.liveFolder);
                    if (!preGit.isWorktree && !preGit.branch.empty())
                    {
                        if (const auto wtPath = AgentSessionEnumerator::FindWorktreeForIssue(u.liveFolder, s.issue); !wtPath.empty())
                        {
                            u.liveFolder = wtPath;
                        }
                    }
                }

                // Live filesystem .git/HEAD & worktree check always wins over stale DB values
                const auto gitInfo = AgentSessionEnumerator::ReadGitCheckoutInfo(u.liveFolder);
                u.repoSlug = gitInfo.repoSlug;
                if (!gitInfo.branch.empty() || gitInfo.isWorktree)
                {
                    u.gitBranch = gitInfo.branch;
                    u.isWorktree = gitInfo.isWorktree;
                    u.worktreeName = gitInfo.worktreeName;

                    struct CachedGitTree
                    {
                        uint64_t tick{ 0 };
                        AgentSessionEnumerator::GitWorkingTreeStatus status;
                    };
                    static std::mutex s_gitCacheMtx;
                    static std::unordered_map<std::wstring, CachedGitTree> s_gitCache;
                    const std::wstring cacheKey = AgentSessionEnumerator::detail::ToLowerW(AgentSessionEnumerator::detail::CleanPath(u.liveFolder));
                    const uint64_t nowTick = GetTickCount64();
                    AgentSessionEnumerator::GitWorkingTreeStatus wtStatus;
                    bool needFetch = true;
                    {
                        std::lock_guard<std::mutex> lock(s_gitCacheMtx);
                        if (auto it = s_gitCache.find(cacheKey); it != s_gitCache.end() && (nowTick - it->second.tick) < 6000)
                        {
                            wtStatus = it->second.status;
                            needFetch = false;
                        }
                    }
                    if (needFetch)
                    {
                        wtStatus = AgentSessionEnumerator::ReadGitWorkingTreeStatus(u.liveFolder, 60);
                        std::lock_guard<std::mutex> lock(s_gitCacheMtx);
                        s_gitCache[cacheKey] = CachedGitTree{ nowTick, wtStatus };
                    }
                    if (wtStatus.valid)
                    {
                        u.hasGitStatus = true;
                        u.trackedChanges = wtStatus.trackedCount;
                        u.untrackedChanges = wtStatus.untrackedCount;
                        u.changedFiles.reserve(wtStatus.files.size());
                        for (const auto& f : wtStatus.files)
                        {
                            u.changedFiles.push_back(Tab::TabGitFileChange{ f.statusCode, f.path, f.untracked });
                        }
                    }
                }
                else
                {
                    // Non-git folder: explicitly clear any stale git change badge
                    u.hasGitStatus = true;
                    u.trackedChanges = 0;
                    u.untrackedChanges = 0;
                    u.changedFiles.clear();
                }

                updates.push_back(std::move(u));
            }

            dispatcher.RunAsync(CoreDispatcherPriority::Low, [weakThis, updates = std::move(updates)]() mutable {
                auto page = weakThis.get();
                if (!page) return;

                const bool indented = (page->_sidebarGroupMode != SidebarGroupMode::Flat);
                for (const auto& u : updates)
                {
                    auto t = u.weakTab.get();
                    if (!t) continue;
                    if (!u.resolvedSessionId.empty() && t->IsManagedAgent() && (u.forceRebind || t->GetBoundSessionId().empty()))
                    {
                        const bool yolo = AgentSessionEnumerator::DetectYoloFlag(t->GetEffectiveAgentCommand());
                        t->SetBoundAgentSession(u.resolvedAgent, u.resolvedSessionId, yolo);
                        page->_SaveManagedAgentsManifest();
                    }
                    Tab::AgentTurnState newTurnState = Tab::AgentTurnState::None;
                    if (u.isAgent)
                    {
                        const uint64_t nowTick = GetTickCount64();
                        const uint64_t lastTick = t->GetLastPtyOutputTick();
                        const uint64_t quietMs = (lastTick > 0 && nowTick >= lastTick) ? (nowTick - lastTick) : UINT64_MAX;
                        const bool ptyWaiting = t->GetPtyLooksWaiting();
                        const bool hasBell = t->TabStatus().BellIndicator();
                        const bool progActive = t->TabStatus().IsProgressRingActive();

                        if (u.dbTurnState == AgentSessionEnumerator::AgentTurnState::WaitingOnUser ||
                            hasBell ||
                            (ptyWaiting && lastTick > 0 && quietMs >= 1200))
                        {
                            newTurnState = Tab::AgentTurnState::WaitingOnUser;
                        }
                        else if (progActive ||
                                 u.dbTurnState == AgentSessionEnumerator::AgentTurnState::Working ||
                                 (lastTick > 0 && quietMs < 3500))
                        {
                            newTurnState = Tab::AgentTurnState::Working;
                        }
                        else
                        {
                            newTurnState = Tab::AgentTurnState::Completed;
                        }
                    }
                    const bool turnChanged = t->SetLiveTurnState(newTurnState);
                    const bool teleChanged = t->UpdateLiveTelemetry(u.model, u.gitBranch, u.isWorktree, u.worktreeName, u.liveFolder, u.repoSlug);
                    const bool gitChanged = u.hasGitStatus
                                                ? t->UpdateLiveGitChanges(u.trackedChanges, u.untrackedChanges, std::move(u.changedFiles))
                                                : false;
                    if (teleChanged || turnChanged || gitChanged)
                    {
                        if (gitChanged && page->_expandedTabGitChanges.count(t.get()) > 0)
                        {
                            page->_RebuildVerticalTabSidebar();
                        }
                        else
                        {
                            for (auto& entry : page->_verticalTabEntries)
                            {
                                if (auto et = entry.tab.get(); et && et.get() == t.get())
                                {
                                    entry.refresh(indented);
                                    break;
                                }
                            }
                        }
                    }
                }
            });
        }).detach();
    }

    void TerminalPage::_AssignSwarmIdToAllUngrouped(const std::wstring& swarmId)
    {
        const std::wstring trimmed = AgentSessionEnumerator::detail::TrimW(swarmId);
        if (trimmed.empty())
        {
            return;
        }
        {
            const bool prevRebuilding = _rebuildingSidebar;
            _rebuildingSidebar = true;
            auto restore = wil::scope_exit([this, prevRebuilding]() {
                _rebuildingSidebar = prevRebuilding;
            });

            for (uint32_t i = 0; i < _tabs.Size(); ++i)
            {
                if (auto tabImpl = _GetTabImpl(_tabs.GetAt(i)))
                {
                    if (tabImpl->GetGroupName().empty())
                    {
                        tabImpl->SetGroupName(winrt::hstring{ trimmed });
                    }
                }
            }
        }
        _RebuildVerticalTabSidebar();
    }

    void TerminalPage::_ShowAssignUngroupedSwarmOverlay()
    {
        auto weakThis = get_weak();
        int ungroupedCount = 0;
        std::vector<std::wstring> existingSwarms;
        std::unordered_set<std::wstring> seenLow;

        for (uint32_t i = 0; i < _tabs.Size(); ++i)
        {
            auto tabImpl = _GetTabImpl(_tabs.GetAt(i));
            if (!tabImpl)
            {
                continue;
            }
            const std::wstring g{ tabImpl->GetGroupName() };
            if (g.empty())
            {
                ++ungroupedCount;
            }
            else
            {
                const auto low = toLowerSidebar(g);
                if (seenLow.insert(low).second)
                {
                    existingSwarms.push_back(g);
                }
            }
        }
        for (const auto& sw : _customSwarms)
        {
            const auto low = toLowerSidebar(sw);
            if (!sw.empty() && low != L"ungrouped" && seenLow.insert(low).second)
            {
                existingSwarms.push_back(sw);
            }
        }
        std::sort(existingSwarms.begin(), existingSwarms.end(), [](const std::wstring& a, const std::wstring& b) {
            return toLowerSidebar(a) < toLowerSidebar(b);
        });

        auto panel = WUX::Controls::StackPanel();
        panel.Spacing(8);
        panel.MinWidth(420);

        auto desc = WUX::Controls::TextBlock();
        desc.Text(winrt::hstring{
            L"Assign a Swarm ID to all " + std::to_wstring(ungroupedCount) + L" ungrouped tab(s):" });
        desc.FontSize(12);
        desc.Opacity(0.85);
        panel.Children().Append(desc);

        auto swarmBox = WUX::Controls::TextBox();
        swarmBox.PlaceholderText(L"e.g. Swarm-1, PIOS, SmoofOS");
        panel.Children().Append(swarmBox);

        auto applyNow = [weakThis, swarmBox]() {
            if (auto p = weakThis.get())
            {
                const std::wstring val{ swarmBox.Text() };
                if (!AgentSessionEnumerator::detail::TrimW(val).empty())
                {
                    p->_AssignSwarmIdToAllUngrouped(val);
                }
            }
        };

        swarmBox.KeyDown([weakThis, applyNow](auto&&, const WUX::Input::KeyRoutedEventArgs& e) {
            if (e.Key() == Windows::System::VirtualKey::Enter)
            {
                applyNow();
                if (auto p = weakThis.get())
                {
                    p->_CloseModalOverlay();
                }
                e.Handled(true);
            }
        });

        if (!existingSwarms.empty())
        {
            auto lbl = WUX::Controls::TextBlock();
            lbl.Text(L"Existing swarms (click to assign immediately):");
            lbl.FontSize(11);
            lbl.Opacity(0.7);
            panel.Children().Append(lbl);

            auto chipRow = WUX::Controls::StackPanel();
            chipRow.Orientation(WUX::Controls::Orientation::Horizontal);
            chipRow.Spacing(4);
            for (const auto& sw : existingSwarms)
            {
                auto b = WUX::Controls::Button();
                b.Content(winrt::box_value(winrt::hstring{ sw }));
                b.FontSize(11);
                b.Padding(WUX::ThicknessHelper::FromLengths(8, 2, 8, 2));
                b.MinHeight(24);
                b.Click([weakThis, sw](auto&&, auto&&) {
                    if (auto p = weakThis.get())
                    {
                        p->_CloseModalOverlay();
                        p->_AssignSwarmIdToAllUngrouped(sw);
                    }
                });
                chipRow.Children().Append(b);
            }
            panel.Children().Append(chipRow);
        }

        _ShowModalOverlay(L"Assign Swarm ID to Ungrouped",
                          panel,
                          L"Assign All",
                          applyNow,
                          L"",
                          nullptr,
                          L"Cancel",
                          swarmBox);
    }

    void TerminalPage::_OnNewSwarmButtonClick(const IInspectable& /*sender*/, const WUX::RoutedEventArgs& /*eventArgs*/)
    {
        _ShowCreateEmptySwarmOverlay();
    }

    void TerminalPage::_ShowCreateEmptySwarmOverlay()
    {
        auto weakThis = get_weak();

        auto panel = WUX::Controls::StackPanel();
        panel.Spacing(8);
        panel.MinWidth(420);

        auto desc = WUX::Controls::TextBlock();
        desc.Text(L"Enter a name for the new empty swarm (you can drag agents into it afterwards):");
        desc.FontSize(12);
        desc.Opacity(0.85);
        desc.TextWrapping(WUX::TextWrapping::Wrap);
        panel.Children().Append(desc);

        auto swarmBox = WUX::Controls::TextBox();
        swarmBox.PlaceholderText(L"e.g. Swarm-2, Release, Backend");
        panel.Children().Append(swarmBox);

        auto createNow = [weakThis, swarmBox]() {
            if (auto p = weakThis.get())
            {
                const std::wstring val{ swarmBox.Text() };
                if (!AgentSessionEnumerator::detail::TrimW(val).empty())
                {
                    p->_CreateEmptySwarm(val);
                }
            }
        };

        swarmBox.KeyDown([weakThis, createNow](auto&&, const WUX::Input::KeyRoutedEventArgs& e) {
            if (e.Key() == Windows::System::VirtualKey::Enter)
            {
                createNow();
                if (auto p = weakThis.get())
                {
                    p->_CloseModalOverlay();
                }
                e.Handled(true);
            }
        });

        _ShowModalOverlay(L"Create New Empty Swarm",
                          panel,
                          L"Create Swarm",
                          createNow,
                          L"",
                          nullptr,
                          L"Cancel",
                          swarmBox);
    }

    void TerminalPage::_CreateEmptySwarm(const std::wstring& swarmName)
    {
        const std::wstring trimmed = AgentSessionEnumerator::detail::TrimW(swarmName);
        if (trimmed.empty())
        {
            return;
        }
        const auto low = toLowerSidebar(trimmed);
        if (low == L"ungrouped")
        {
            return;
        }

        const bool inCustom = std::any_of(_customSwarms.begin(), _customSwarms.end(), [&](const std::wstring& s) {
            return toLowerSidebar(s) == low;
        });
        if (!inCustom)
        {
            _customSwarms.push_back(trimmed);
        }

        const bool inOrder = std::any_of(_sidebarGroupOrder.begin(), _sidebarGroupOrder.end(), [&](const std::wstring& s) {
            return toLowerSidebar(s) == low;
        });
        if (!inOrder)
        {
            _sidebarGroupOrder.push_back(trimmed);
        }

        _collapsedSidebarGroups.erase(trimmed);

        if (_sidebarGroupMode != SidebarGroupMode::BySwarm && _sidebarGroupMode != SidebarGroupMode::BySwarmIssue)
        {
            _sidebarGroupMode = SidebarGroupMode::BySwarm;
            if (auto grpCombo = this->SidebarGroupByCombo())
            {
                _initializingSidebarControls = true;
                grpCombo.SelectedIndex(static_cast<int>(_sidebarGroupMode));
                _initializingSidebarControls = false;
            }
        }

        _SaveSidebarPreferences();
        _RebuildVerticalTabSidebar();
    }

    void TerminalPage::_DeleteEmptySwarm(const std::wstring& swarmName)
    {
        const auto low = toLowerSidebar(swarmName);
        _customSwarms.erase(
            std::remove_if(_customSwarms.begin(), _customSwarms.end(), [&](const std::wstring& s) {
                return toLowerSidebar(s) == low;
            }),
            _customSwarms.end());
        _sidebarGroupOrder.erase(
            std::remove_if(_sidebarGroupOrder.begin(), _sidebarGroupOrder.end(), [&](const std::wstring& s) {
                return toLowerSidebar(s) == low;
            }),
            _sidebarGroupOrder.end());
        _collapsedSidebarGroups.erase(swarmName);
        _SaveSidebarPreferences();
        _RebuildVerticalTabSidebar();
    }

    void TerminalPage::_MoveTabToSwarm(winrt::com_ptr<Tab> tab, const std::wstring& targetSwarm)
    {
        if (!tab)
        {
            return;
        }
        std::wstring target = AgentSessionEnumerator::detail::TrimW(targetSwarm);
        if (toLowerSidebar(target) == L"ungrouped")
        {
            target.clear();
        }
        if (tab->GetGroupName() == winrt::hstring{ target })
        {
            return;
        }

        tab->SetTabMetadata(tab->GetWorkingIssue(),
                            tab->GetWorkingFolderOverride(),
                            tab->GetAgentCommandOverride(),
                            winrt::hstring{ target });
        _SaveManagedAgentsManifest();

        const std::wstring expandKey = target.empty() ? L"Ungrouped" : target;
        _collapsedSidebarGroups.erase(expandKey);
        _RebuildVerticalTabSidebar();
    }

    void TerminalPage::_SyncVerticalTabSelection()
    {
        if (!_verticalTabListView)
        {
            return;
        }

        const auto focusedTab = _GetFocusedTabImpl();
        int32_t targetIndex = -1;
        if (focusedTab)
        {
            for (size_t i = 0; i < _verticalDisplayTabs.size(); ++i)
            {
                if (auto t = _verticalDisplayTabs[i].get(); t && t.get() == focusedTab.get())
                {
                    targetIndex = gsl::narrow_cast<int32_t>(i);
                    break;
                }
            }
        }

        const bool prevSync = _syncingTabSelection;
        _syncingTabSelection = true;
        _verticalTabListView.SelectedIndex(targetIndex);
        _syncingTabSelection = prevSync;
    }

    void TerminalPage::_RebuildVerticalTabSidebar()
    {
        if (!_verticalTabListView || _rebuildingSidebar)
        {
            return;
        }

        _rebuildingSidebar = true;
        const bool prevSync = _syncingTabSelection;
        _syncingTabSelection = true;
        auto cleanup = wil::scope_exit([this, prevSync]() {
            _syncingTabSelection = prevSync;
            _rebuildingSidebar = false;
        });

        // Build lookup of live tab entries matching _tabs
        std::vector<VerticalTabEntry> aliveEntries;
        aliveEntries.reserve(_verticalTabEntries.size());
        std::unordered_map<Tab*, size_t> entryByPtr;
        for (auto& e : _verticalTabEntries)
        {
            if (auto t = e.tab.get())
            {
                entryByPtr[t.get()] = aliveEntries.size();
                aliveEntries.push_back(std::move(e));
            }
        }
        _verticalTabEntries = std::move(aliveEntries);

        struct TabRowItem
        {
            winrt::com_ptr<Tab> tab;
            size_t entryIndex{ 0 };
            uint32_t originalIndex{ 0 };
            std::wstring groupKey;
            std::wstring agent;
            std::wstring title;
            std::wstring issue;
            std::wstring folder;
        };

        std::vector<TabRowItem> items;
        items.reserve(_tabs.Size());
        for (uint32_t i = 0; i < _tabs.Size(); ++i)
        {
            const auto tabImpl = _GetTabImpl(_tabs.GetAt(i));
            if (!tabImpl)
            {
                continue;
            }
            const auto it = entryByPtr.find(tabImpl.get());
            if (it == entryByPtr.end())
            {
                continue;
            }
            TabRowItem row{};
            row.tab = tabImpl;
            row.entryIndex = it->second;
            row.originalIndex = i;
            row.agent = std::wstring{ tabImpl->GetEffectiveAgentCommand() };
            row.title = std::wstring{ tabImpl->Title() };
            row.issue = std::wstring{ tabImpl->GetWorkingIssue() };
            row.folder = std::wstring{ Tab::FormatShortFolder(tabImpl->GetEffectiveWorkingFolder()) };

            switch (_sidebarGroupMode)
            {
            case SidebarGroupMode::ByConsole:
            {
                const auto visual = getConsoleVisual(row.agent);
                row.groupKey = (!row.agent.empty() && std::wstring_view(visual.displayName) == L"Console") ? row.agent : std::wstring{ visual.displayName };
                break;
            }
            case SidebarGroupMode::BySwarm:
            case SidebarGroupMode::BySwarmIssue:
            {
                const auto g = std::wstring{ tabImpl->GetGroupName() };
                row.groupKey = g.empty() ? L"Ungrouped" : g;
                break;
            }
            case SidebarGroupMode::ByFolder:
                row.groupKey = row.folder.empty() ? L"No Folder" : row.folder;
                break;
            case SidebarGroupMode::Flat:
            default:
                row.groupKey.clear();
                break;
            }
            items.push_back(std::move(row));
        }

        auto sortRows = [this](std::vector<TabRowItem>& vec) {
            if (_sidebarSortMode == SidebarSortMode::Manual)
            {
                return;
            }
            std::stable_sort(vec.begin(), vec.end(), [this](const TabRowItem& a, const TabRowItem& b) {
                switch (_sidebarSortMode)
                {
                case SidebarSortMode::Title:
                    return toLowerSidebar(a.title) < toLowerSidebar(b.title);
                case SidebarSortMode::Console:
                {
                    const auto ca = toLowerSidebar(a.agent);
                    const auto cb = toLowerSidebar(b.agent);
                    if (ca != cb) return ca < cb;
                    return toLowerSidebar(a.title) < toLowerSidebar(b.title);
                }
                case SidebarSortMode::Issue:
                {
                    const int ia = parseIssueSortNumber(a.issue);
                    const int ib = parseIssueSortNumber(b.issue);
                    if (ia != ib) return ia < ib;
                    return toLowerSidebar(a.title) < toLowerSidebar(b.title);
                }
                case SidebarSortMode::Folder:
                {
                    const auto fa = toLowerSidebar(a.folder);
                    const auto fb = toLowerSidebar(b.folder);
                    if (fa != fb) return fa < fb;
                    return toLowerSidebar(a.title) < toLowerSidebar(b.title);
                }
                default:
                    return a.originalIndex < b.originalIndex;
                }
            });
        };

        auto lvItems = _verticalTabListView.Items();

        // Build target flat/grouped structure first so we can skip Clear()/Append()
        // completely when nothing structurally changed (eliminates sidebar flicker).
        std::map<std::wstring, std::vector<TabRowItem>> grouped;
        std::vector<std::wstring> finalOrder;
        bool anyExpanded = false;

        struct DisplaySlot
        {
            bool isHeader{ false };
            std::wstring headerKey;
            Tab* tabPtr{ nullptr };
            size_t entryIndex{ 0 };
        };
        std::vector<DisplaySlot> desired;
        desired.reserve(items.size() * 2);

        if (_sidebarGroupMode == SidebarGroupMode::Flat)
        {
            sortRows(items);
            for (const auto& row : items)
            {
                desired.push_back({ false, {}, row.tab.get(), row.entryIndex });
            }
        }
        else
        {
            std::vector<std::wstring> discoveredOrder;
            for (auto& row : items)
            {
                if (grouped.find(row.groupKey) == grouped.end())
                {
                    discoveredOrder.push_back(row.groupKey);
                }
                grouped[row.groupKey].push_back(std::move(row));
            }

            if (_sidebarGroupMode == SidebarGroupMode::BySwarm || _sidebarGroupMode == SidebarGroupMode::BySwarmIssue)
            {
                for (const auto& sw : _customSwarms)
                {
                    const auto swLow = toLowerSidebar(sw);
                    if (sw.empty() || swLow == L"ungrouped") continue;
                    const bool exists = std::any_of(grouped.begin(), grouped.end(), [&](const auto& kv) {
                        return toLowerSidebar(kv.first) == swLow;
                    });
                    if (!exists)
                    {
                        grouped[sw];
                        discoveredOrder.push_back(sw);
                    }
                }
            }

            for (const auto& savedKey : _sidebarGroupOrder)
            {
                if (grouped.find(savedKey) != grouped.end())
                {
                    finalOrder.push_back(savedKey);
                }
            }
            bool deferredUngrouped = false;
            for (const auto& discKey : discoveredOrder)
            {
                if (std::find(finalOrder.begin(), finalOrder.end(), discKey) != finalOrder.end())
                {
                    continue;
                }
                if ((_sidebarGroupMode == SidebarGroupMode::BySwarm || _sidebarGroupMode == SidebarGroupMode::BySwarmIssue) &&
                    discKey == L"Ungrouped")
                {
                    deferredUngrouped = true;
                    continue;
                }
                finalOrder.push_back(discKey);
            }
            if (deferredUngrouped)
            {
                finalOrder.push_back(L"Ungrouped");
            }

            for (const auto& groupKey : finalOrder)
            {
                auto& groupRows = grouped[groupKey];
                sortRows(groupRows);
                const bool isCollapsed = (_collapsedSidebarGroups.find(groupKey) != _collapsedSidebarGroups.end());
                if (!isCollapsed)
                {
                    anyExpanded = true;
                }
                desired.push_back({ true, groupKey, nullptr, 0 });
                if (!isCollapsed)
                {
                    for (const auto& row : groupRows)
                    {
                        desired.push_back({ false, {}, row.tab.get(), row.entryIndex });
                    }
                }
            }
        }

        struct GroupStatusCounts
        {
            int running{ 0 };
            int blocked{ 0 };
            int readyToPr{ 0 };
            int prReady{ 0 };
            int notFinished{ 0 };
            int needsAttention{ 0 };
            int total() const noexcept
            {
                return running + blocked + readyToPr + prReady + notFinished + needsAttention;
            }
            std::wstring formatKey(size_t rowCount) const
            {
                return L"H:" + std::to_wstring(rowCount) + L":" + std::to_wstring(running) + L":" + std::to_wstring(blocked) + L":" +
                       std::to_wstring(readyToPr) + L":" + std::to_wstring(prReady) + L":" +
                       std::to_wstring(notFinished) + L":" + std::to_wstring(needsAttention);
            }
        };

        auto computeGroupStatus = [this](const std::vector<TabRowItem>& rows) -> GroupStatusCounts {
            GroupStatusCounts c{};
            for (const auto& row : rows)
            {
                if (!row.tab)
                {
                    continue;
                }
                bool isAgent = row.tab->IsManagedAgent();
                if (!isAgent)
                {
                    const std::wstring cmdLow = toLowerSidebar(row.tab->GetEffectiveAgentCommand());
                    if (!cmdLow.empty() && cmdLow != L"web")
                    {
                        isAgent = (cmdLow.find(L"agy") != std::wstring::npos ||
                                   cmdLow.find(L"antigravity") != std::wstring::npos ||
                                   cmdLow.find(L"grok") != std::wstring::npos ||
                                   cmdLow.find(L"claude") != std::wstring::npos ||
                                   cmdLow.find(L"codex") != std::wstring::npos ||
                                   cmdLow.find(L"copilot") != std::wstring::npos ||
                                   cmdLow.find(L"opencode") != std::wstring::npos);
                    }
                }
                if (!isAgent)
                {
                    continue;
                }
                const uintptr_t k = reinterpret_cast<uintptr_t>(row.tab.get());
                WatchdogPhase ph = WatchdogPhase::Idle;
                if (auto it = _watchdogStates.find(k); it != _watchdogStates.end())
                {
                    ph = it->second.phase;
                }
                switch (ph)
                {
                case WatchdogPhase::Blocked: ++c.blocked; break;
                case WatchdogPhase::RequestedPr: ++c.readyToPr; break;
                case WatchdogPhase::PrReviewFired: ++c.prReady; break;
                case WatchdogPhase::NudgedContinue: ++c.notFinished; break;
                case WatchdogPhase::NeedsAttention: ++c.needsAttention; break;
                case WatchdogPhase::Idle:
                case WatchdogPhase::Checking:
                default:
                    ++c.running;
                    break;
                }
            }
            return c;
        };

        // Build ref-key signature per tab (open unacked refs + expand state) so changes trigger a rebuild
        std::vector<std::wstring> currentRefKeys;
        currentRefKeys.reserve(desired.size());
        for (const auto& slot : desired)
        {
            if (slot.isHeader)
            {
                if (auto git = grouped.find(slot.headerKey); git != grouped.end())
                {
                    currentRefKeys.push_back(computeGroupStatus(git->second).formatKey(git->second.size()));
                }
                else
                {
                    currentRefKeys.emplace_back();
                }
                continue;
            }
            if (!slot.tabPtr)
            {
                currentRefKeys.emplace_back();
                continue;
            }
            std::vector<GitHubCliHelper::GhItem> openPrs;
            std::vector<GitHubCliHelper::GhItem> openIssues;
            winrt::com_ptr<Tab> tabRef;
            tabRef.copy_from(slot.tabPtr);
            _CollectOpenRefsForTab(tabRef, openPrs, openIssues);
            const bool prExp = (_expandedTabPrRefs.count(slot.tabPtr) > 0);
            const bool issExp = (_expandedTabIssueRefs.count(slot.tabPtr) > 0);
            std::wstring key = (prExp ? L"PE1:" : L"PE0:");
            for (const auto& pr : openPrs)
            {
                key += std::to_wstring(pr.number) + L",";
            }
            key += (issExp ? L"|IE1:" : L"|IE0:");
            for (const auto& iss : openIssues)
            {
                key += std::to_wstring(iss.number) + L",";
            }
            const bool gitExp = (_expandedTabGitChanges.count(slot.tabPtr) > 0);
            const auto& gitFiles = slot.tabPtr->GetLiveChangedFiles();
            key += (gitExp ? L"|GE1:" : L"|GE0:") +
                   std::to_wstring(slot.tabPtr->GetLiveTrackedChanges()) + L":" +
                   std::to_wstring(slot.tabPtr->GetLiveUntrackedChanges()) + L":" +
                   std::to_wstring(gitFiles.size());
            if (gitExp)
            {
                for (size_t gi = 0; gi < (std::min)(gitFiles.size(), size_t{ 8 }); ++gi)
                {
                    key += L";" + gitFiles[gi].statusCode + L":" + gitFiles[gi].path;
                }
            }
            currentRefKeys.push_back(std::move(key));
        }

        // Fast path: if structure matches current ListView, refresh rows in-place and avoid Clear()!
        bool structureSame = (_sidebarGroupMode != SidebarGroupMode::BySwarmIssue) &&
                             (_verticalDisplayTabs.size() == _verticalDisplayHeaders.size()) &&
                             (_lastRenderedRefKeys == currentRefKeys) &&
                             (_lastRenderedGroupMode == _sidebarGroupMode) &&
                             (_lastRenderedCollapsedGroups == _collapsedSidebarGroups);
        if (structureSame)
        {
            size_t tabOrHdrCursor = 0;
            for (const auto& slot : desired)
            {
                while (tabOrHdrCursor < _verticalDisplayTabs.size() &&
                       _verticalDisplayHeaders[tabOrHdrCursor].empty() &&
                       _verticalDisplayTabs[tabOrHdrCursor].get() == nullptr)
                {
                    ++tabOrHdrCursor;
                }
                if (tabOrHdrCursor >= _verticalDisplayTabs.size())
                {
                    structureSame = false;
                    break;
                }
                if (slot.isHeader)
                {
                    if (_verticalDisplayHeaders[tabOrHdrCursor] != slot.headerKey || _verticalDisplayTabs[tabOrHdrCursor].get() != nullptr)
                    {
                        structureSame = false;
                        break;
                    }
                }
                else
                {
                    const auto cur = _verticalDisplayTabs[tabOrHdrCursor].get();
                    if (!_verticalDisplayHeaders[tabOrHdrCursor].empty() || !cur || cur.get() != slot.tabPtr)
                    {
                        structureSame = false;
                        break;
                    }
                }
                ++tabOrHdrCursor;
            }
            if (structureSame)
            {
                while (tabOrHdrCursor < _verticalDisplayTabs.size() &&
                       _verticalDisplayHeaders[tabOrHdrCursor].empty() &&
                       _verticalDisplayTabs[tabOrHdrCursor].get() == nullptr)
                {
                    ++tabOrHdrCursor;
                }
                if (tabOrHdrCursor != _verticalDisplayTabs.size())
                {
                    structureSame = false;
                }
            }
        }

        if (structureSame)
        {
            const bool indented = (_sidebarGroupMode != SidebarGroupMode::Flat);
            for (const auto& slot : desired)
            {
                if (!slot.isHeader)
                {
                    _verticalTabEntries[slot.entryIndex].refresh(indented);
                }
            }
            if (!_isModalOverlayOpen)
            {
                _SyncVerticalTabSelection();
            }
            return;
        }

        // Structural change: rebuild ListView items
        lvItems.Clear();
        _verticalDisplayTabs.clear();
        _verticalDisplayHeaders.clear();
        _lastRenderedGroupMode = _sidebarGroupMode;
        _lastRenderedCollapsedGroups = _collapsedSidebarGroups;
        _lastRenderedRefKeys = std::move(currentRefKeys);

        auto appendCapturedRefRows = [this, &lvItems](const winrt::com_ptr<Tab>& tabPtr, bool groupIndented) {
            if (!tabPtr)
            {
                return;
            }
            std::vector<GitHubCliHelper::GhItem> openPrs;
            std::vector<GitHubCliHelper::GhItem> openIssues;
            _CollectOpenRefsForTab(tabPtr, openPrs, openIssues);

            const bool showPrs = !openPrs.empty() && (_expandedTabPrRefs.count(tabPtr.get()) > 0);
            const bool showIssues = !openIssues.empty() && (_expandedTabIssueRefs.count(tabPtr.get()) > 0);
            const int gitTracked = tabPtr->GetLiveTrackedChanges();
            const int gitUntracked = tabPtr->GetLiveUntrackedChanges();
            const int gitTotal = gitTracked + gitUntracked;
            const bool showGitChanges = (gitTotal > 0) && (_expandedTabGitChanges.count(tabPtr.get()) > 0);
            if (!showPrs && !showIssues && !showGitChanges)
            {
                return;
            }

            auto weakThis = get_weak();
            auto weakTab = tabPtr->get_weak();

            auto makeRefBtn = [](const wchar_t* glyph, const wchar_t* tip, Windows::UI::Color tint) {
                auto btn = WUX::Controls::Button();
                btn.Padding(WUX::ThicknessHelper::FromLengths(3, 1, 3, 1));
                btn.MinWidth(20);
                btn.MinHeight(18);
                btn.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(40, tint.R, tint.G, tint.B) });
                btn.BorderThickness(WUX::ThicknessHelper::FromUniformLength(0));
                WUX::Controls::FontIcon ic;
                ic.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
                ic.Glyph(glyph);
                ic.FontSize(9.5);
                ic.Foreground(WUX::Media::SolidColorBrush{ tint });
                btn.Content(ic);
                WUX::Controls::ToolTipService::SetToolTip(btn, winrt::box_value(tip));
                return btn;
            };

            auto appendSection = [&](bool isPrSection, const std::vector<GitHubCliHelper::GhItem>& list) {
                const auto accent = isPrSection
                                        ? Windows::UI::ColorHelper::FromArgb(255, 168, 85, 247)
                                        : Windows::UI::ColorHelper::FromArgb(255, 34, 197, 94);
                const wchar_t* hdrGlyph = isPrSection ? L"\xE8F1" : L"\xE946";
                const std::wstring hdrLabel = (isPrSection ? L"Pull Requests (" : L"Issues (") + std::to_wstring(list.size()) + L")";

                std::vector<int> allNums;
                allNums.reserve(list.size());
                for (const auto& it : list) allNums.push_back(it.number);

                // Compact sub-header row with Acknowledge-All button
                auto hGrid = WUX::Controls::Grid();
                hGrid.Margin(WUX::ThicknessHelper::FromLengths(groupIndented ? 20.0 : 10.0, 1, 2, 1));
                hGrid.Padding(WUX::ThicknessHelper::FromLengths(4, 2, 2, 2));
                hGrid.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(3));
                hGrid.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(30, accent.R, accent.G, accent.B) });

                WUX::Controls::ColumnDefinition hcIcon, hcTitle, hcAckAll;
                hcIcon.Width(WUX::GridLengthHelper::Auto());
                hcTitle.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
                hcAckAll.Width(WUX::GridLengthHelper::Auto());
                hGrid.ColumnDefinitions().Append(hcIcon);
                hGrid.ColumnDefinitions().Append(hcTitle);
                hGrid.ColumnDefinitions().Append(hcAckAll);

                WUX::Controls::FontIcon hic;
                hic.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
                hic.Glyph(hdrGlyph);
                hic.FontSize(10);
                hic.Foreground(WUX::Media::SolidColorBrush{ accent });
                hic.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 5, 0));
                hic.VerticalAlignment(WUX::VerticalAlignment::Center);
                WUX::Controls::Grid::SetColumn(hic, 0);
                hGrid.Children().Append(hic);

                auto ht = WUX::Controls::TextBlock();
                ht.Text(winrt::hstring{ hdrLabel });
                ht.FontSize(10);
                ht.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
                ht.VerticalAlignment(WUX::VerticalAlignment::Center);
                WUX::Controls::Grid::SetColumn(ht, 1);
                hGrid.Children().Append(ht);

                auto ackAllBtn = makeRefBtn(L"\xE73E", isPrSection ? L"Acknowledge all PRs (hide from tab)" : L"Acknowledge all issues (hide from tab)", Windows::UI::ColorHelper::FromArgb(255, 148, 163, 184));
                ackAllBtn.Click([weakThis, weakTab, isPrSection, allNums](auto&&, auto&&) {
                    if (auto t = weakTab.get())
                    {
                        t->AcknowledgeAllGitHubRefs(allNums);
                        if (auto p = weakThis.get())
                        {
                            if (isPrSection) p->_expandedTabPrRefs.erase(t.get());
                            else p->_expandedTabIssueRefs.erase(t.get());
                            p->_RebuildVerticalTabSidebar();
                        }
                    }
                });
                WUX::Controls::Grid::SetColumn(ackAllBtn, 2);
                hGrid.Children().Append(ackAllBtn);

                lvItems.Append(hGrid);
                _verticalDisplayTabs.emplace_back();
                _verticalDisplayHeaders.emplace_back();

                // Each open unacknowledged ref row
                for (const auto& item : list)
                {
                    const std::wstring url = item.url;
                    const std::wstring numLabel = (item.isPr ? L"PR #" : L"Issue #") + std::to_wstring(item.number);

                    std::wstring repoSlug = L"WillEastbury/SmoofOS";
                    if (const auto ghPos = url.find(L"github.com/"); ghPos != std::wstring::npos)
                    {
                        const auto rest = url.substr(ghPos + 11);
                        const auto s1 = rest.find(L'/');
                        const auto s2 = (s1 != std::wstring::npos) ? rest.find(L'/', s1 + 1) : std::wstring::npos;
                        if (s2 != std::wstring::npos)
                        {
                            repoSlug = rest.substr(0, s2);
                        }
                    }

                    auto rGrid = WUX::Controls::Grid();
                    rGrid.Margin(WUX::ThicknessHelper::FromLengths(groupIndented ? 26.0 : 16.0, 0, 2, 1));
                    rGrid.Padding(WUX::ThicknessHelper::FromLengths(4, 2, 2, 2));
                    rGrid.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(3));
                    rGrid.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(14, 255, 255, 255) });

                    WUX::Controls::ColumnDefinition cPill, cTitle, cBtns;
                    cPill.Width(WUX::GridLengthHelper::Auto());
                    cTitle.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
                    cBtns.Width(WUX::GridLengthHelper::Auto());
                    rGrid.ColumnDefinitions().Append(cPill);
                    rGrid.ColumnDefinitions().Append(cTitle);
                    rGrid.ColumnDefinitions().Append(cBtns);

                    auto pill = WUX::Controls::Border();
                    pill.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(3));
                    pill.Padding(WUX::ThicknessHelper::FromLengths(4, 0, 4, 1));
                    pill.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 4, 0));
                    pill.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(52, accent.R, accent.G, accent.B) });
                    pill.VerticalAlignment(WUX::VerticalAlignment::Center);
                    auto pt = WUX::Controls::TextBlock();
                    pt.Text(winrt::hstring{ L"#" + std::to_wstring(item.number) });
                    pt.FontSize(9.5);
                    pt.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
                    pill.Child(pt);
                    WUX::Controls::Grid::SetColumn(pill, 0);
                    rGrid.Children().Append(pill);

                    auto tBlock = WUX::Controls::TextBlock();
                    tBlock.Text(winrt::hstring{ item.title });
                    tBlock.FontSize(10);
                    tBlock.Opacity(0.88);
                    tBlock.TextTrimming(WUX::TextTrimming::CharacterEllipsis);
                    tBlock.MaxLines(1);
                    tBlock.VerticalAlignment(WUX::VerticalAlignment::Center);
                    tBlock.Tapped([weakThis, item, repoSlug](auto&&, auto&&) {
                        if (auto p = weakThis.get())
                        {
                            p->_ghSelectedRepo = repoSlug;
                            p->_ShowGitHubItemDetailOverlay(item);
                        }
                    });
                    WUX::Controls::Grid::SetColumn(tBlock, 1);
                    rGrid.Children().Append(tBlock);

                    auto btns = WUX::Controls::StackPanel();
                    btns.Orientation(WUX::Controls::Orientation::Horizontal);
                    btns.Spacing(1);

                    auto ackBtn = makeRefBtn(L"\xE73E", L"Acknowledge (hide from this tab)", Windows::UI::ColorHelper::FromArgb(255, 74, 222, 128));
                    ackBtn.Click([weakThis, weakTab, num = item.number](auto&&, auto&&) {
                        if (auto t = weakTab.get())
                        {
                            t->AcknowledgeGitHubRef(num);
                        }
                        if (auto p = weakThis.get())
                        {
                            p->_RebuildVerticalTabSidebar();
                        }
                    });
                    btns.Children().Append(ackBtn);

                    auto extBtn = makeRefBtn(L"\xE8A7", L"Open in Default Browser", Windows::UI::ColorHelper::FromArgb(255, 148, 163, 184));
                    extBtn.Click([weakThis, url](auto&&, auto&&) {
                        if (auto p = weakThis.get()) p->_OpenExternalBrowser(url);
                    });
                    btns.Children().Append(extBtn);

                    auto webBtn = makeRefBtn(L"\xE774", L"Open in Web Tab", Windows::UI::ColorHelper::FromArgb(255, 56, 189, 248));
                    webBtn.Click([weakThis, weakTab, url, numLabel, item](auto&&, auto&&) {
                        if (auto p = weakThis.get())
                        {
                            std::wstring sw;
                            if (auto t = weakTab.get()) sw = std::wstring{ t->GetGroupName() };
                            if (sw.empty())
                            {
                                for (const auto& lbl : item.labels)
                                {
                                    const auto low = toLowerSidebar(lbl.name);
                                    if (low.rfind(L"swarm:", 0) == 0)
                                    {
                                        sw = AgentSessionEnumerator::detail::TrimW(lbl.name.substr(6));
                                        if (!sw.empty()) break;
                                    }
                                }
                            }
                            const std::wstring issTag = (item.isPr ? L"PR#" : L"#") + std::to_wstring(item.number);
                            p->_CreateWebViewTab(winrt::hstring{ url }, winrt::hstring{ numLabel }, issTag, sw);
                        }
                    });
                    btns.Children().Append(webBtn);

                    auto chatBtn = makeRefBtn(L"\xE8BD", item.isPr ? L"Chat about this PR" : L"Chat about this issue", Windows::UI::ColorHelper::FromArgb(255, 16, 163, 127));
                    chatBtn.Click([weakThis, weakTab, item, repoSlug](auto&&, auto&&) {
                        if (auto p = weakThis.get())
                        {
                            std::wstring sw;
                            if (auto t = weakTab.get()) sw = std::wstring{ t->GetGroupName() };
                            p->_ghSelectedRepo = repoSlug;
                            p->_ChatAboutGitHubItem(item, sw);
                        }
                    });
                    btns.Children().Append(chatBtn);

                    WUX::Controls::Grid::SetColumn(btns, 2);
                    rGrid.Children().Append(btns);

                    WUX::Controls::ToolTipService::SetToolTip(rGrid, winrt::box_value(winrt::hstring{ numLabel + L": " + item.title + L"\n" + url }));

                    auto rMenu = WUX::Controls::MenuFlyout();
                    auto addRm = [&rMenu](const wchar_t* text, const wchar_t* glyph, std::function<void()> fn) {
                        auto mi = WUX::Controls::MenuFlyoutItem();
                        mi.Text(text);
                        WUX::Controls::FontIcon ic;
                        ic.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
                        ic.Glyph(glyph);
                        mi.Icon(ic);
                        mi.Click([fn = std::move(fn)](auto&&, auto&&) { fn(); });
                        rMenu.Items().Append(mi);
                    };
                    addRm(L"Acknowledge / Dismiss", L"\xE73E", [weakThis, weakTab, num = item.number]() {
                        if (auto t = weakTab.get()) t->AcknowledgeGitHubRef(num);
                        if (auto p = weakThis.get()) p->_RebuildVerticalTabSidebar();
                    });
                    addRm(L"Inspect Details & Comments", L"\xE8A5", [weakThis, item, repoSlug]() {
                        if (auto p = weakThis.get()) { p->_ghSelectedRepo = repoSlug; p->_ShowGitHubItemDetailOverlay(item); }
                    });
                    addRm(L"Open in Default Browser", L"\xE8A7", [weakThis, url]() {
                        if (auto p = weakThis.get()) p->_OpenExternalBrowser(url);
                    });
                    addRm(L"Open in Web Tab", L"\xE774", [weakThis, weakTab, url, numLabel, item]() {
                        if (auto p = weakThis.get())
                        {
                            std::wstring sw;
                            if (auto t = weakTab.get()) sw = std::wstring{ t->GetGroupName() };
                            const std::wstring issTag = (item.isPr ? L"PR#" : L"#") + std::to_wstring(item.number);
                            p->_CreateWebViewTab(winrt::hstring{ url }, winrt::hstring{ numLabel }, issTag, sw);
                        }
                    });
                    addRm(item.isPr ? L"Chat about this PR" : L"Chat about this issue", L"\xE8BD", [weakThis, weakTab, item, repoSlug]() {
                        if (auto p = weakThis.get())
                        {
                            std::wstring sw;
                            if (auto t = weakTab.get()) sw = std::wstring{ t->GetGroupName() };
                            p->_ghSelectedRepo = repoSlug;
                            p->_ChatAboutGitHubItem(item, sw);
                        }
                    });
                    addRm(item.isPr ? L"Spin Up Agent for PR..." : L"Spin Up Agent for Issue...", L"\xE99A", [weakThis, weakTab, item, repoSlug]() {
                        if (auto p = weakThis.get())
                        {
                            std::wstring sw;
                            if (auto t = weakTab.get()) sw = std::wstring{ t->GetGroupName() };
                            p->_ghSelectedRepo = repoSlug;
                            p->_SpinUpAgentForGitHubItem(item, sw);
                        }
                    });
                    rGrid.ContextFlyout(rMenu);

                    lvItems.Append(rGrid);
                    _verticalDisplayTabs.emplace_back();
                    _verticalDisplayHeaders.emplace_back();
                }
            };

            if (showPrs) appendSection(true, openPrs);
            if (showIssues) appendSection(false, openIssues);
            if (showGitChanges)
            {
                const auto accent = (gitTotal >= 15)
                                        ? Windows::UI::ColorHelper::FromArgb(255, 239, 68, 68)
                                        : Windows::UI::ColorHelper::FromArgb(255, 245, 158, 11);
                const std::wstring hdrLabel = L"Changes (" + std::to_wstring(gitTracked) + L" tracked · " +
                                              std::to_wstring(gitUntracked) + L" untracked)";

                auto hGrid = WUX::Controls::Grid();
                hGrid.Margin(WUX::ThicknessHelper::FromLengths(groupIndented ? 20.0 : 10.0, 1, 2, 1));
                hGrid.Padding(WUX::ThicknessHelper::FromLengths(4, 2, 2, 2));
                hGrid.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(3));
                hGrid.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(30, accent.R, accent.G, accent.B) });

                WUX::Controls::ColumnDefinition hcIcon, hcTitle, hcClose;
                hcIcon.Width(WUX::GridLengthHelper::Auto());
                hcTitle.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
                hcClose.Width(WUX::GridLengthHelper::Auto());
                hGrid.ColumnDefinitions().Append(hcIcon);
                hGrid.ColumnDefinitions().Append(hcTitle);
                hGrid.ColumnDefinitions().Append(hcClose);

                WUX::Controls::FontIcon hic;
                hic.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
                hic.Glyph(L"\xE70F");
                hic.FontSize(10);
                hic.Foreground(WUX::Media::SolidColorBrush{ accent });
                hic.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 5, 0));
                hic.VerticalAlignment(WUX::VerticalAlignment::Center);
                WUX::Controls::Grid::SetColumn(hic, 0);
                hGrid.Children().Append(hic);

                auto ht = WUX::Controls::TextBlock();
                ht.Text(winrt::hstring{ hdrLabel });
                ht.FontSize(10);
                ht.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
                ht.VerticalAlignment(WUX::VerticalAlignment::Center);
                WUX::Controls::Grid::SetColumn(ht, 1);
                hGrid.Children().Append(ht);

                auto hideBtn = makeRefBtn(L"\xE711", L"Collapse changed files", Windows::UI::ColorHelper::FromArgb(255, 148, 163, 184));
                hideBtn.Click([weakThis, weakTab](auto&&, auto&&) {
                    if (auto t = weakTab.get())
                    {
                        if (auto p = weakThis.get())
                        {
                            p->_expandedTabGitChanges.erase(t.get());
                            p->_RebuildVerticalTabSidebar();
                        }
                    }
                });
                WUX::Controls::Grid::SetColumn(hideBtn, 2);
                hGrid.Children().Append(hideBtn);

                lvItems.Append(hGrid);
                _verticalDisplayTabs.emplace_back();
                _verticalDisplayHeaders.emplace_back();

                const std::wstring baseFolder{ tabPtr->GetEffectiveWorkingFolder() };
                const auto& files = tabPtr->GetLiveChangedFiles();
                auto appendFileRow = [&](const Tab::TabGitFileChange& f) {
                    Windows::UI::Color sc = Windows::UI::ColorHelper::FromArgb(255, 245, 158, 11); // M
                    if (f.untracked) sc = Windows::UI::ColorHelper::FromArgb(255, 168, 85, 247);
                    else if (f.statusCode.find(L'D') != std::wstring::npos) sc = Windows::UI::ColorHelper::FromArgb(255, 239, 68, 68);
                    else if (f.statusCode.find(L'A') != std::wstring::npos) sc = Windows::UI::ColorHelper::FromArgb(255, 34, 197, 94);
                    else if (f.statusCode.find(L'R') != std::wstring::npos) sc = Windows::UI::ColorHelper::FromArgb(255, 56, 189, 248);

                    auto rGrid = WUX::Controls::Grid();
                    rGrid.Margin(WUX::ThicknessHelper::FromLengths(groupIndented ? 26.0 : 16.0, 0, 2, 1));
                    rGrid.Padding(WUX::ThicknessHelper::FromLengths(4, 2, 4, 2));
                    rGrid.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(3));
                    rGrid.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(14, 255, 255, 255) });

                    WUX::Controls::ColumnDefinition cCode, cPath;
                    cCode.Width(WUX::GridLengthHelper::Auto());
                    cPath.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
                    rGrid.ColumnDefinitions().Append(cCode);
                    rGrid.ColumnDefinitions().Append(cPath);

                    auto stBadge = WUX::Controls::Border();
                    stBadge.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(2));
                    stBadge.Padding(WUX::ThicknessHelper::FromLengths(3, 0, 3, 0));
                    stBadge.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 5, 0));
                    stBadge.MinWidth(20);
                    stBadge.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(50, sc.R, sc.G, sc.B) });
                    auto stTxt = WUX::Controls::TextBlock();
                    stTxt.Text(winrt::hstring{ f.statusCode });
                    stTxt.FontFamily(WUX::Media::FontFamily{ L"Cascadia Mono, Consolas" });
                    stTxt.FontSize(9);
                    stTxt.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
                    stTxt.Foreground(WUX::Media::SolidColorBrush{ sc });
                    stTxt.HorizontalAlignment(WUX::HorizontalAlignment::Center);
                    stBadge.Child(stTxt);
                    WUX::Controls::Grid::SetColumn(stBadge, 0);
                    rGrid.Children().Append(stBadge);

                    auto pTxt = WUX::Controls::TextBlock();
                    pTxt.Text(winrt::hstring{ f.path });
                    pTxt.FontFamily(WUX::Media::FontFamily{ L"Cascadia Mono, Consolas" });
                    pTxt.FontSize(10);
                    pTxt.TextTrimming(WUX::TextTrimming::CharacterEllipsis);
                    pTxt.MaxLines(1);
                    pTxt.VerticalAlignment(WUX::VerticalAlignment::Center);
                    WUX::Controls::Grid::SetColumn(pTxt, 1);
                    rGrid.Children().Append(pTxt);

                    std::wstring fullPath;
                    try
                    {
                        fullPath = (std::filesystem::path(baseFolder) / f.path).lexically_normal().wstring();
                    }
                    catch (...)
                    {
                        fullPath = baseFolder + L"\\" + f.path;
                    }
                    WUX::Controls::ToolTipService::SetToolTip(rGrid, winrt::box_value(winrt::hstring{ f.statusCode + L"  " + fullPath }));

                    auto rMenu = WUX::Controls::MenuFlyout();
                    auto addFm = [&rMenu](const wchar_t* text, const wchar_t* glyph, std::function<void()> fn) {
                        auto mi = WUX::Controls::MenuFlyoutItem();
                        mi.Text(text);
                        WUX::Controls::FontIcon ic;
                        ic.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
                        ic.Glyph(glyph);
                        mi.Icon(ic);
                        mi.Click([fn = std::move(fn)](auto&&, auto&&) { fn(); });
                        rMenu.Items().Append(mi);
                    };
                    addFm(L"Open File", L"\xE8E5", [fullPath]() {
                        ShellExecuteW(nullptr, L"open", fullPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    });
                    addFm(L"Reveal in Explorer", L"\xE8B7", [fullPath]() {
                        const std::wstring args = L"/select,\"" + fullPath + L"\"";
                        ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
                    });
                    addFm(L"Copy Relative Path", L"\xE8C8", [relPath = f.path]() {
                        try
                        {
                            Windows::ApplicationModel::DataTransfer::DataPackage dp;
                            dp.SetText(winrt::hstring{ relPath });
                            Windows::ApplicationModel::DataTransfer::Clipboard::SetContent(dp);
                        }
                        catch (...) {}
                    });
                    rGrid.ContextFlyout(rMenu);

                    lvItems.Append(rGrid);
                    _verticalDisplayTabs.emplace_back();
                    _verticalDisplayHeaders.emplace_back();
                };

                for (const auto& f : files)
                {
                    if (!f.untracked) appendFileRow(f);
                }
                for (const auto& f : files)
                {
                    if (f.untracked) appendFileRow(f);
                }
                if (gitTotal > static_cast<int>(files.size()))
                {
                    auto moreTxt = WUX::Controls::TextBlock();
                    moreTxt.Text(winrt::hstring{ L"... and " + std::to_wstring(gitTotal - static_cast<int>(files.size())) + L" more changed file(s)" });
                    moreTxt.FontSize(9.5);
                    moreTxt.Opacity(0.55);
                    moreTxt.Margin(WUX::ThicknessHelper::FromLengths(groupIndented ? 30.0 : 20.0, 1, 2, 2));
                    lvItems.Append(moreTxt);
                    _verticalDisplayTabs.emplace_back();
                    _verticalDisplayHeaders.emplace_back();
                }
            }
        };

        if (_sidebarGroupMode == SidebarGroupMode::Flat)
        {
            for (const auto& slot : desired)
            {
                auto& entry = _verticalTabEntries[slot.entryIndex];
                entry.refresh(false);
                lvItems.Append(entry.rootGrid);
                _verticalDisplayTabs.push_back(entry.tab);
                _verticalDisplayHeaders.emplace_back();
                appendCapturedRefRows(entry.tab.get(), false);
            }
        }
        else
        {
            auto weakThis = get_weak();

            for (const auto& groupKey : finalOrder)
            {
                auto& groupRows = grouped[groupKey];
                const bool isCollapsed = (_collapsedSidebarGroups.find(groupKey) != _collapsedSidebarGroups.end());

                // Determine group header accent color + glyph
                Windows::UI::Color accent = Windows::UI::ColorHelper::FromArgb(255, 148, 163, 184);
                const wchar_t* glyph = L"\xE8B7";
                if (_sidebarGroupMode == SidebarGroupMode::ByConsole)
                {
                    const auto visual = getConsoleVisual(groupKey);
                    accent = visual.accent;
                    glyph = visual.glyph;
                }
                else if (_sidebarGroupMode == SidebarGroupMode::BySwarm || _sidebarGroupMode == SidebarGroupMode::BySwarmIssue)
                {
                    accent = (groupKey == L"Ungrouped")
                                 ? Windows::UI::ColorHelper::FromArgb(255, 120, 130, 145)
                                 : Windows::UI::ColorHelper::FromArgb(255, 168, 85, 247);
                    glyph = L"\xE902";
                }
                else if (_sidebarGroupMode == SidebarGroupMode::ByFolder)
                {
                    accent = Windows::UI::ColorHelper::FromArgb(255, 250, 204, 21);
                    glyph = L"\xE8B7";
                }

                // Accordion/Tree header Grid: [Chevron | AccentBar | Icon | Title (*) | CountBadge]
                auto hdr = WUX::Controls::Grid();
                hdr.Padding(WUX::ThicknessHelper::FromLengths(4, 3, 4, 3));
                hdr.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(4));
                hdr.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(22, 255, 255, 255) });

                WUX::Controls::RowDefinition rTop, rStatus;
                rTop.Height(WUX::GridLengthHelper::Auto());
                rStatus.Height(WUX::GridLengthHelper::Auto());
                hdr.RowDefinitions().Append(rTop);
                hdr.RowDefinitions().Append(rStatus);

                WUX::Controls::ColumnDefinition cChev, cBar, cIcon, cTitle, cCount;
                cChev.Width(WUX::GridLengthHelper::Auto());
                cBar.Width(WUX::GridLengthHelper::Auto());
                cIcon.Width(WUX::GridLengthHelper::Auto());
                cTitle.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
                cCount.Width(WUX::GridLengthHelper::Auto());
                hdr.ColumnDefinitions().Append(cChev);
                hdr.ColumnDefinitions().Append(cBar);
                hdr.ColumnDefinitions().Append(cIcon);
                hdr.ColumnDefinitions().Append(cTitle);
                hdr.ColumnDefinitions().Append(cCount);

                WUX::Controls::FontIcon chevIcon;
                chevIcon.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
                chevIcon.Glyph(isCollapsed ? L"\xE76C" : L"\xE70D");
                chevIcon.FontSize(9.5);
                chevIcon.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 5, 0));
                chevIcon.VerticalAlignment(WUX::VerticalAlignment::Center);
                chevIcon.Opacity(0.8);
                WUX::Controls::Grid::SetColumn(chevIcon, 0);
                hdr.Children().Append(chevIcon);

                auto bar = WUX::Controls::Border();
                bar.Width(3);
                bar.Height(14);
                bar.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(1.5));
                bar.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 5, 0));
                bar.Background(WUX::Media::SolidColorBrush{ accent });
                bar.VerticalAlignment(WUX::VerticalAlignment::Center);
                WUX::Controls::Grid::SetColumn(bar, 1);
                hdr.Children().Append(bar);

                WUX::Controls::FontIcon grpIcon;
                grpIcon.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
                grpIcon.Glyph(glyph);
                grpIcon.FontSize(11);
                grpIcon.Foreground(WUX::Media::SolidColorBrush{ accent });
                grpIcon.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 5, 0));
                grpIcon.VerticalAlignment(WUX::VerticalAlignment::Center);
                WUX::Controls::Grid::SetColumn(grpIcon, 2);
                hdr.Children().Append(grpIcon);

                auto grpTitle = WUX::Controls::TextBlock();
                grpTitle.Text(winrt::hstring{ groupKey });
                grpTitle.FontSize(11.5);
                grpTitle.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
                grpTitle.TextTrimming(WUX::TextTrimming::CharacterEllipsis);
                grpTitle.MaxLines(1);
                grpTitle.VerticalAlignment(WUX::VerticalAlignment::Center);
                WUX::Controls::Grid::SetColumn(grpTitle, 3);
                hdr.Children().Append(grpTitle);

                auto countBadge = WUX::Controls::Border();
                countBadge.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(8));
                countBadge.Padding(WUX::ThicknessHelper::FromLengths(6, 0, 6, 1));
                countBadge.Margin(WUX::ThicknessHelper::FromLengths(4, 0, 0, 0));
                auto countBg = accent;
                countBg.A = 50;
                countBadge.Background(WUX::Media::SolidColorBrush{ countBg });
                countBadge.VerticalAlignment(WUX::VerticalAlignment::Center);
                auto countText = WUX::Controls::TextBlock();
                countText.Text(winrt::to_hstring(groupRows.size()));
                countText.FontSize(10);
                countText.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
                countBadge.Child(countText);
                WUX::Controls::Grid::SetColumn(countBadge, 4);
                hdr.Children().Append(countBadge);

                const auto stCounts = computeGroupStatus(groupRows);
                if (stCounts.total() > 0)
                {
                    auto statusRow = WUX::Controls::StackPanel();
                    statusRow.Orientation(WUX::Controls::Orientation::Horizontal);
                    statusRow.Spacing(4);
                    statusRow.Margin(WUX::ThicknessHelper::FromLengths(18, 3, 2, 0));

                    std::wstring tip;
                    auto addPill = [&statusRow, &tip](int count, const wchar_t* shortLbl, const wchar_t* fullLbl, Windows::UI::Color col) {
                        if (count <= 0) return;
                        auto pill = WUX::Controls::Border();
                        pill.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(3));
                        pill.Padding(WUX::ThicknessHelper::FromLengths(5, 0, 5, 1));
                        pill.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(52, col.R, col.G, col.B) });
                        auto txt = WUX::Controls::TextBlock();
                        txt.Text(winrt::hstring{ std::wstring{ shortLbl } + L" " + std::to_wstring(count) });
                        txt.FontSize(9);
                        txt.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
                        txt.Foreground(WUX::Media::SolidColorBrush{ col });
                        pill.Child(txt);
                        statusRow.Children().Append(pill);
                        if (!tip.empty()) tip += L"  ·  ";
                        tip += std::wstring{ fullLbl } + L": " + std::to_wstring(count);
                    };

                    addPill(stCounts.running, L"Run", L"Running", Windows::UI::ColorHelper::FromArgb(255, 59, 130, 246));
                    addPill(stCounts.blocked, L"Blk", L"Blocked", Windows::UI::ColorHelper::FromArgb(255, 234, 179, 8));
                    addPill(stCounts.readyToPr, L"R2PR", L"Ready to PR", Windows::UI::ColorHelper::FromArgb(255, 16, 185, 129));
                    addPill(stCounts.prReady, L"PR", L"PR Ready", Windows::UI::ColorHelper::FromArgb(255, 168, 85, 247));
                    addPill(stCounts.notFinished, L"NF", L"Not Finished", Windows::UI::ColorHelper::FromArgb(255, 249, 115, 22));
                    addPill(stCounts.needsAttention, L"Attn", L"Needs Attention", Windows::UI::ColorHelper::FromArgb(255, 239, 68, 68));

                    if (!tip.empty())
                    {
                        WUX::Controls::ToolTipService::SetToolTip(statusRow, winrt::box_value(winrt::hstring{ tip }));
                    }
                    WUX::Controls::Grid::SetRow(statusRow, 1);
                    WUX::Controls::Grid::SetColumn(statusRow, 0);
                    WUX::Controls::Grid::SetColumnSpan(statusRow, 5);
                    hdr.Children().Append(statusRow);
                }

                // Context menu on group header to order swarm/groups & expand/collapse
                auto hdrMenu = WUX::Controls::MenuFlyout();

                if ((_sidebarGroupMode == SidebarGroupMode::BySwarm || _sidebarGroupMode == SidebarGroupMode::BySwarmIssue) &&
                    groupKey == L"Ungrouped")
                {
                    auto assignItem = WUX::Controls::MenuFlyoutItem();
                    assignItem.Text(L"Assign Swarm ID to All Ungrouped...");
                    WUX::Controls::FontIcon assignIcon;
                    assignIcon.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
                    assignIcon.Glyph(L"\xE902");
                    assignItem.Icon(assignIcon);
                    assignItem.Click([weakThis](auto&&, auto&&) {
                        if (auto p = weakThis.get()) p->_ShowAssignUngroupedSwarmOverlay();
                    });
                    hdrMenu.Items().Append(assignItem);

                    std::vector<std::wstring> existingSwarms;
                    for (const auto& k : finalOrder)
                    {
                        if (k != L"Ungrouped" && !k.empty())
                        {
                            existingSwarms.push_back(k);
                        }
                    }
                    if (!existingSwarms.empty())
                    {
                        auto sub = WUX::Controls::MenuFlyoutSubItem();
                        sub.Text(L"Assign All Ungrouped To");
                        WUX::Controls::FontIcon subIcon;
                        subIcon.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
                        subIcon.Glyph(L"\xE72A");
                        sub.Icon(subIcon);
                        for (const auto& sw : existingSwarms)
                        {
                            auto mi = WUX::Controls::MenuFlyoutItem();
                            mi.Text(winrt::hstring{ sw });
                            mi.Click([weakThis, sw](auto&&, auto&&) {
                                if (auto p = weakThis.get()) p->_AssignSwarmIdToAllUngrouped(sw);
                            });
                            sub.Items().Append(mi);
                        }
                        hdrMenu.Items().Append(sub);
                    }

                    hdrMenu.Items().Append(WUX::Controls::MenuFlyoutSeparator());
                }

                auto upGrp = WUX::Controls::MenuFlyoutItem();
                upGrp.Text(L"Move Group Up");
                upGrp.Click([weakThis, groupKey](auto&&, auto&&) {
                    if (auto p = weakThis.get()) p->_MoveSidebarGroup(groupKey, -1);
                });
                hdrMenu.Items().Append(upGrp);

                auto dnGrp = WUX::Controls::MenuFlyoutItem();
                dnGrp.Text(L"Move Group Down");
                dnGrp.Click([weakThis, groupKey](auto&&, auto&&) {
                    if (auto p = weakThis.get()) p->_MoveSidebarGroup(groupKey, +1);
                });
                hdrMenu.Items().Append(dnGrp);

                hdrMenu.Items().Append(WUX::Controls::MenuFlyoutSeparator());

                auto toggleGrp = WUX::Controls::MenuFlyoutItem();
                toggleGrp.Text(isCollapsed ? L"Expand Group" : L"Collapse Group");
                toggleGrp.Click([weakThis, groupKey, isCollapsed](auto&&, auto&&) {
                    if (auto p = weakThis.get())
                    {
                        if (isCollapsed) p->_collapsedSidebarGroups.erase(groupKey);
                        else p->_collapsedSidebarGroups.insert(groupKey);
                        p->_RebuildVerticalTabSidebar();
                    }
                });
                hdrMenu.Items().Append(toggleGrp);

                auto expandAll = WUX::Controls::MenuFlyoutItem();
                expandAll.Text(L"Expand All Groups");
                expandAll.Click([weakThis](auto&&, auto&&) {
                    if (auto p = weakThis.get())
                    {
                        p->_collapsedSidebarGroups.clear();
                        p->_RebuildVerticalTabSidebar();
                    }
                });
                hdrMenu.Items().Append(expandAll);

                auto collapseAll = WUX::Controls::MenuFlyoutItem();
                collapseAll.Text(L"Collapse All Groups");
                collapseAll.Click([weakThis](auto&&, auto&&) {
                    if (auto p = weakThis.get())
                    {
                        for (const auto& k : p->_sidebarGroupOrder)
                        {
                            p->_collapsedSidebarGroups.insert(k);
                        }
                        for (const auto& h : p->_verticalDisplayHeaders)
                        {
                            if (!h.empty()) p->_collapsedSidebarGroups.insert(h);
                        }
                        p->_RebuildVerticalTabSidebar();
                    }
                });
                hdrMenu.Items().Append(collapseAll);

                if (_sidebarGroupMode == SidebarGroupMode::BySwarm || _sidebarGroupMode == SidebarGroupMode::BySwarmIssue)
                {
                    auto newSwarmItem = WUX::Controls::MenuFlyoutItem();
                    newSwarmItem.Text(L"Create New Swarm...");
                    WUX::Controls::FontIcon newSwarmIcon;
                    newSwarmIcon.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
                    newSwarmIcon.Glyph(L"\xE710");
                    newSwarmItem.Icon(newSwarmIcon);
                    newSwarmItem.Click([weakThis](auto&&, auto&&) {
                        if (auto p = weakThis.get()) p->_ShowCreateEmptySwarmOverlay();
                    });
                    hdrMenu.Items().Append(newSwarmItem);

                    if (groupRows.empty() && groupKey != L"Ungrouped")
                    {
                        auto delSwarmItem = WUX::Controls::MenuFlyoutItem();
                        delSwarmItem.Text(L"Delete Empty Swarm");
                        WUX::Controls::FontIcon delSwarmIcon;
                        delSwarmIcon.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
                        delSwarmIcon.Glyph(L"\xE74D");
                        delSwarmItem.Icon(delSwarmIcon);
                        delSwarmItem.Click([weakThis, groupKey](auto&&, auto&&) {
                            if (auto p = weakThis.get()) p->_DeleteEmptySwarm(groupKey);
                        });
                        hdrMenu.Items().Append(delSwarmItem);
                    }
                    hdrMenu.Items().Append(WUX::Controls::MenuFlyoutSeparator());

                    hdr.AllowDrop(true);
                    hdr.DragOver([weakThis, hdr, groupKey](auto&&, WUX::DragEventArgs const& args) {
                        auto p = weakThis.get();
                        if (!p || !p->_draggedSidebarTab.get()) return;
                        args.AcceptedOperation(Windows::ApplicationModel::DataTransfer::DataPackageOperation::Move);
                        args.DragUIOverride().Caption(winrt::hstring{ L"Move to " + groupKey });
                        hdr.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(90, 168, 85, 247) });
                        args.Handled(true);
                    });
                    hdr.DragLeave([hdr](auto&&, auto&&) {
                        hdr.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(22, 255, 255, 255) });
                    });
                    hdr.Drop([weakThis, hdr, groupKey](auto&&, WUX::DragEventArgs const& args) {
                        hdr.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(22, 255, 255, 255) });
                        auto p = weakThis.get();
                        if (!p) return;
                        if (auto dragged = p->_draggedSidebarTab.get())
                        {
                            p->_MoveTabToSwarm(dragged, groupKey == L"Ungrouped" ? L"" : groupKey);
                            p->_draggedSidebarTab = nullptr;
                            args.Handled(true);
                        }
                    });
                }

                hdr.ContextFlyout(hdrMenu);

                lvItems.Append(hdr);
                _verticalDisplayTabs.emplace_back();
                _verticalDisplayHeaders.push_back(groupKey);

                if (!isCollapsed && groupRows.empty() &&
                    (_sidebarGroupMode == SidebarGroupMode::BySwarm || _sidebarGroupMode == SidebarGroupMode::BySwarmIssue))
                {
                    auto dropZone = WUX::Controls::Border();
                    dropZone.Padding(WUX::ThicknessHelper::FromLengths(8, 5, 8, 5));
                    dropZone.Margin(WUX::ThicknessHelper::FromLengths(16, 2, 4, 2));
                    dropZone.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(4));
                    dropZone.BorderThickness(WUX::ThicknessHelper::FromUniformLength(1));
                    dropZone.BorderBrush(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(70, 168, 85, 247) });
                    dropZone.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(14, 168, 85, 247) });
                    dropZone.AllowDrop(true);

                    auto dropTxt = WUX::Controls::TextBlock();
                    dropTxt.Text(L"Drop agents here...");
                    dropTxt.FontSize(10.5);
                    dropTxt.FontStyle(Windows::UI::Text::FontStyle::Italic);
                    dropTxt.Opacity(0.65);
                    dropZone.Child(dropTxt);

                    dropZone.DragOver([weakThis, dropZone, groupKey](auto&&, WUX::DragEventArgs const& args) {
                        auto p = weakThis.get();
                        if (!p || !p->_draggedSidebarTab.get()) return;
                        args.AcceptedOperation(Windows::ApplicationModel::DataTransfer::DataPackageOperation::Move);
                        args.DragUIOverride().Caption(winrt::hstring{ L"Move to " + groupKey });
                        dropZone.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(80, 168, 85, 247) });
                        args.Handled(true);
                    });
                    dropZone.DragLeave([dropZone](auto&&, auto&&) {
                        dropZone.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(14, 168, 85, 247) });
                    });
                    dropZone.Drop([weakThis, dropZone, groupKey](auto&&, WUX::DragEventArgs const& args) {
                        dropZone.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(14, 168, 85, 247) });
                        auto p = weakThis.get();
                        if (!p) return;
                        if (auto dragged = p->_draggedSidebarTab.get())
                        {
                            p->_MoveTabToSwarm(dragged, groupKey == L"Ungrouped" ? L"" : groupKey);
                            p->_draggedSidebarTab = nullptr;
                            args.Handled(true);
                        }
                    });

                    lvItems.Append(dropZone);
                    _verticalDisplayTabs.emplace_back();
                    _verticalDisplayHeaders.emplace_back();
                }

                if (!isCollapsed)
                {
                    if (_sidebarGroupMode == SidebarGroupMode::BySwarmIssue)
                    {
                        const std::wstring defaultRepo = _ghSelectedRepo.empty() ? L"WillEastbury/SmoofOS" : _ghSelectedRepo;
                        const auto cacheKey = toLowerSidebar(defaultRepo);
                        const auto cacheIt = _ghOpenCache.find(cacheKey);
                        const RepoOpenGitHubCache* repoCache = (cacheIt != _ghOpenCache.end()) ? &cacheIt->second : nullptr;

                        auto makeMiniActionBtn = [](const wchar_t* glyph, const wchar_t* text, const wchar_t* tip, Windows::UI::Color tint) {
                            auto b = WUX::Controls::Button();
                            b.Padding(WUX::ThicknessHelper::FromLengths(6, 2, 6, 2));
                            b.MinHeight(22);
                            b.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(40, tint.R, tint.G, tint.B) });
                            b.BorderThickness(WUX::ThicknessHelper::FromUniformLength(0));
                            auto sp = WUX::Controls::StackPanel();
                            sp.Orientation(WUX::Controls::Orientation::Horizontal);
                            sp.Spacing(3);
                            WUX::Controls::FontIcon ic;
                            ic.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
                            ic.Glyph(glyph);
                            ic.FontSize(9.5);
                            ic.Foreground(WUX::Media::SolidColorBrush{ tint });
                            sp.Children().Append(ic);
                            auto tb = WUX::Controls::TextBlock();
                            tb.Text(text);
                            tb.FontSize(9.5);
                            tb.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
                            sp.Children().Append(tb);
                            b.Content(sp);
                            WUX::Controls::ToolTipService::SetToolTip(b, winrt::box_value(tip));
                            return b;
                        };

                        struct IssueBucket
                        {
                            GitHubCliHelper::GhItem item;
                            std::vector<size_t> rowIndices;
                        };
                        std::map<std::pair<bool, int>, IssueBucket> buckets;
                        std::vector<size_t> noIssueRows;

                        for (size_t ri = 0; ri < groupRows.size(); ++ri)
                        {
                            const auto& row = groupRows[ri];
                            bool hasAnyRef = false;
                            const std::wstring wIss{ row.tab->GetWorkingIssue() };
                            if (!wIss.empty())
                            {
                                const auto hashPos = wIss.find(L'#');
                                if (hashPos != std::wstring::npos)
                                {
                                    const int num = _wtoi(wIss.c_str() + hashPos + 1);
                                    if (num > 0)
                                    {
                                        const bool isPr = (toLowerSidebar(wIss).find(L"pr") != std::wstring::npos);
                                        auto& b = buckets[{ isPr, num }];
                                        if (b.item.number == 0)
                                        {
                                            if (repoCache)
                                            {
                                                const auto& map = isPr ? repoCache->openPrs : repoCache->openIssues;
                                                if (auto it = map.find(num); it != map.end()) b.item = it->second;
                                            }
                                            if (b.item.number == 0)
                                            {
                                                b.item.isPr = isPr;
                                                b.item.number = num;
                                                b.item.title = (isPr ? L"PR #" : L"Issue #") + std::to_wstring(num);
                                                b.item.state = L"OPEN";
                                                b.item.url = L"https://github.com/" + defaultRepo + (isPr ? L"/pull/" : L"/issues/") + std::to_wstring(num);
                                            }
                                        }
                                        if (std::find(b.rowIndices.begin(), b.rowIndices.end(), ri) == b.rowIndices.end())
                                        {
                                            b.rowIndices.push_back(ri);
                                        }
                                        hasAnyRef = true;
                                    }
                                }
                            }

                            std::vector<GitHubCliHelper::GhItem> openPrs;
                            std::vector<GitHubCliHelper::GhItem> openIssues;
                            _CollectOpenRefsForTab(row.tab, openPrs, openIssues);
                            for (const auto& pr : openPrs)
                            {
                                auto& b = buckets[{ true, pr.number }];
                                if (b.item.number == 0) b.item = pr;
                                if (std::find(b.rowIndices.begin(), b.rowIndices.end(), ri) == b.rowIndices.end())
                                    b.rowIndices.push_back(ri);
                                hasAnyRef = true;
                            }
                            for (const auto& iss : openIssues)
                            {
                                auto& b = buckets[{ false, iss.number }];
                                if (b.item.number == 0) b.item = iss;
                                if (std::find(b.rowIndices.begin(), b.rowIndices.end(), ri) == b.rowIndices.end())
                                    b.rowIndices.push_back(ri);
                                hasAnyRef = true;
                            }
                            if (!hasAnyRef)
                            {
                                noIssueRows.push_back(ri);
                            }
                        }

                        // Sort issues before PRs, newest number first
                        std::vector<IssueBucket*> sortedBuckets;
                        sortedBuckets.reserve(buckets.size());
                        for (auto& kv : buckets) sortedBuckets.push_back(&kv.second);
                        std::sort(sortedBuckets.begin(), sortedBuckets.end(), [](const IssueBucket* a, const IssueBucket* b) {
                            if (a->item.isPr != b->item.isPr) return !a->item.isPr;
                            return a->item.number > b->item.number;
                        });

                        std::unordered_set<Tab*> placedTabs;
                        for (const auto* bp : sortedBuckets)
                        {
                            const auto itemCopy = bp->item;
                            const auto issAccent = itemCopy.isPr
                                                       ? Windows::UI::ColorHelper::FromArgb(255, 168, 85, 247)
                                                       : Windows::UI::ColorHelper::FromArgb(255, 34, 197, 94);
                            const std::wstring issCollapseKey = groupKey + L"|" + (itemCopy.isPr ? L"P" : L"I") + std::to_wstring(itemCopy.number);
                            const bool issCollapsed = (_collapsedSwarmIssues.find(issCollapseKey) != _collapsedSwarmIssues.end());

                            auto iHdr = WUX::Controls::Grid();
                            iHdr.Margin(WUX::ThicknessHelper::FromLengths(12, 2, 2, 1));
                            iHdr.Padding(WUX::ThicknessHelper::FromLengths(5, 3, 5, 3));
                            iHdr.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(4));
                            iHdr.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(30, issAccent.R, issAccent.G, issAccent.B) });
                            WUX::Controls::ColumnDefinition icChev, icNum, icTitle, icCnt;
                            icChev.Width(WUX::GridLengthHelper::Auto());
                            icNum.Width(WUX::GridLengthHelper::Auto());
                            icTitle.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
                            icCnt.Width(WUX::GridLengthHelper::Auto());
                            iHdr.ColumnDefinitions().Append(icChev);
                            iHdr.ColumnDefinitions().Append(icNum);
                            iHdr.ColumnDefinitions().Append(icTitle);
                            iHdr.ColumnDefinitions().Append(icCnt);

                            WUX::Controls::FontIcon iChev;
                            iChev.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
                            iChev.Glyph(issCollapsed ? L"\xE76C" : L"\xE70D");
                            iChev.FontSize(8.5);
                            iChev.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 4, 0));
                            iChev.VerticalAlignment(WUX::VerticalAlignment::Center);
                            WUX::Controls::Grid::SetColumn(iChev, 0);
                            iHdr.Children().Append(iChev);

                            auto numTxt = WUX::Controls::TextBlock();
                            numTxt.Text(winrt::hstring{ (itemCopy.isPr ? L"PR#" : L"#") + std::to_wstring(itemCopy.number) });
                            numTxt.FontSize(10.5);
                            numTxt.FontWeight(Windows::UI::Text::FontWeights::Bold());
                            numTxt.Foreground(WUX::Media::SolidColorBrush{ issAccent });
                            numTxt.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 5, 0));
                            numTxt.VerticalAlignment(WUX::VerticalAlignment::Center);
                            WUX::Controls::Grid::SetColumn(numTxt, 1);
                            iHdr.Children().Append(numTxt);

                            auto tTxt = WUX::Controls::TextBlock();
                            tTxt.Text(winrt::hstring{ itemCopy.title });
                            tTxt.FontSize(10.5);
                            tTxt.TextTrimming(WUX::TextTrimming::CharacterEllipsis);
                            tTxt.MaxLines(1);
                            tTxt.VerticalAlignment(WUX::VerticalAlignment::Center);
                            WUX::Controls::Grid::SetColumn(tTxt, 2);
                            iHdr.Children().Append(tTxt);

                            auto cBadge = WUX::Controls::TextBlock();
                            cBadge.Text(winrt::to_hstring(bp->rowIndices.size()));
                            cBadge.FontSize(9.5);
                            cBadge.Opacity(0.75);
                            cBadge.Margin(WUX::ThicknessHelper::FromLengths(4, 0, 0, 0));
                            cBadge.VerticalAlignment(WUX::VerticalAlignment::Center);
                            WUX::Controls::Grid::SetColumn(cBadge, 3);
                            iHdr.Children().Append(cBadge);

                            iHdr.Tapped([weakThis, issCollapseKey](auto&&, auto&&) {
                                if (auto p = weakThis.get())
                                {
                                    if (p->_collapsedSwarmIssues.count(issCollapseKey)) p->_collapsedSwarmIssues.erase(issCollapseKey);
                                    else p->_collapsedSwarmIssues.insert(issCollapseKey);
                                    p->_RebuildVerticalTabSidebar();
                                }
                            });
                            WUX::Controls::ToolTipService::SetToolTip(iHdr, winrt::box_value(winrt::hstring{ itemCopy.title + L"\n" + itemCopy.url }));

                            lvItems.Append(iHdr);
                            _verticalDisplayTabs.emplace_back();
                            _verticalDisplayHeaders.emplace_back();

                            if (!issCollapsed)
                            {
                                // Inline Workspace Action Strip: Web View | Chat GPT | + Agent
                                auto actRow = WUX::Controls::StackPanel();
                                actRow.Orientation(WUX::Controls::Orientation::Horizontal);
                                actRow.Spacing(4);
                                actRow.Margin(WUX::ThicknessHelper::FromLengths(22, 1, 2, 2));

                                auto webBtn = makeMiniActionBtn(L"\xE774", L"Web View", L"Open GitHub Issue/PR in Web Tab", Windows::UI::ColorHelper::FromArgb(255, 56, 189, 248));
                                webBtn.Click([weakThis, itemCopy, groupKey](auto&&, auto&&) {
                                    if (auto p = weakThis.get())
                                    {
                                        const std::wstring ns = std::to_wstring(itemCopy.number);
                                        const std::wstring lbl = (itemCopy.isPr ? L"PR #" : L"Issue #") + ns;
                                        const std::wstring issTag = (itemCopy.isPr ? L"PR#" : L"#") + ns;
                                        const std::wstring sw = (groupKey == L"Ungrouped") ? L"" : groupKey;
                                        p->_CreateWebViewTab(winrt::hstring{ itemCopy.url }, winrt::hstring{ lbl }, issTag, sw);
                                    }
                                });
                                actRow.Children().Append(webBtn);

                                auto gptBtn = makeMiniActionBtn(L"\xE8BD", L"Chat GPT", itemCopy.isPr ? L"Chat with ChatGPT about this PR" : L"Chat with ChatGPT about this issue", Windows::UI::ColorHelper::FromArgb(255, 16, 163, 127));
                                gptBtn.Click([weakThis, itemCopy, groupKey, defaultRepo](auto&&, auto&&) {
                                    if (auto p = weakThis.get())
                                    {
                                        const std::wstring sw = (groupKey == L"Ungrouped") ? L"" : groupKey;
                                        p->_ghSelectedRepo = defaultRepo;
                                        p->_ChatAboutGitHubItem(itemCopy, sw);
                                    }
                                });
                                actRow.Children().Append(gptBtn);

                                auto agBtn = makeMiniActionBtn(L"\xE99A", L"+ Agent", L"Spin up a new agent in this swarm for this issue", Windows::UI::ColorHelper::FromArgb(255, 168, 85, 247));
                                agBtn.Click([weakThis, itemCopy, groupKey, defaultRepo](auto&&, auto&&) {
                                    if (auto p = weakThis.get())
                                    {
                                        p->_ghSelectedRepo = defaultRepo;
                                        std::wstring folderName = L"SmoofOS";
                                        for (const auto& r : p->_ghRepos)
                                        {
                                            if (toLowerSidebar(r.slug) == toLowerSidebar(defaultRepo))
                                            {
                                                folderName = r.folderName;
                                                break;
                                            }
                                        }
                                        NewAgentPrefill pf;
                                        pf.repoName = folderName;
                                        pf.groupName = (groupKey == L"Ungrouped") ? L"" : groupKey;
                                        const std::wstring ns = std::to_wstring(itemCopy.number);
                                        pf.issueNumber = (itemCopy.isPr ? L"PR#" : L"#") + ns;
                                        pf.tabTitle = folderName + L" " + pf.issueNumber;
                                        pf.initialPrompt = L"Read AGENTS.md in this repository first, then pull GitHub " +
                                                           std::wstring(itemCopy.isPr ? L"PR #" : L"issue #") + ns +
                                                           L" — \"" + itemCopy.title + L"\" — following AGENTS.md.";
                                        p->_ShowNewAgentLauncherDialog(std::move(pf));
                                    }
                                });
                                actRow.Children().Append(agBtn);

                                lvItems.Append(actRow);
                                _verticalDisplayTabs.emplace_back();
                                _verticalDisplayHeaders.emplace_back();

                                // Referencing agent tabs
                                for (const size_t ri : bp->rowIndices)
                                {
                                    auto& row = groupRows[ri];
                                    if (placedTabs.insert(row.tab.get()).second)
                                    {
                                        auto& entry = _verticalTabEntries[row.entryIndex];
                                        entry.refresh(true);
                                        lvItems.Append(entry.rootGrid);
                                        _verticalDisplayTabs.push_back(entry.tab);
                                        _verticalDisplayHeaders.emplace_back();
                                    }
                                    else
                                    {
                                        auto linkRow = WUX::Controls::Grid();
                                        linkRow.Margin(WUX::ThicknessHelper::FromLengths(24, 1, 2, 1));
                                        linkRow.Padding(WUX::ThicknessHelper::FromLengths(6, 3, 6, 3));
                                        linkRow.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(3));
                                        linkRow.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(18, 255, 255, 255) });
                                        auto lt = WUX::Controls::TextBlock();
                                        lt.Text(winrt::hstring{ L"↗ " + std::wstring{ row.tab->Title() } });
                                        lt.FontSize(10.5);
                                        lt.Opacity(0.8);
                                        lt.TextTrimming(WUX::TextTrimming::CharacterEllipsis);
                                        linkRow.Children().Append(lt);
                                        auto weakTarget = row.tab->get_weak();
                                        linkRow.Tapped([weakThis, weakTarget](auto&&, auto&&) {
                                            auto p = weakThis.get();
                                            auto t = weakTarget.get();
                                            if (!p || !t) return;
                                            if (auto idx = p->_GetTabIndex(*t))
                                            {
                                                p->_SelectTab(*idx);
                                            }
                                        });
                                        lvItems.Append(linkRow);
                                        _verticalDisplayTabs.emplace_back();
                                        _verticalDisplayHeaders.emplace_back();
                                    }
                                }
                            }
                        }

                        if (!noIssueRows.empty())
                        {
                            auto nHdr = WUX::Controls::TextBlock();
                            nHdr.Text(winrt::hstring{ L"No Issue Linked (" + std::to_wstring(noIssueRows.size()) + L")" });
                            nHdr.FontSize(10);
                            nHdr.Opacity(0.55);
                            nHdr.Margin(WUX::ThicknessHelper::FromLengths(14, 4, 0, 1));
                            lvItems.Append(nHdr);
                            _verticalDisplayTabs.emplace_back();
                            _verticalDisplayHeaders.emplace_back();

                            for (const size_t ri : noIssueRows)
                            {
                                auto& row = groupRows[ri];
                                if (placedTabs.insert(row.tab.get()).second)
                                {
                                    auto& entry = _verticalTabEntries[row.entryIndex];
                                    entry.refresh(true);
                                    lvItems.Append(entry.rootGrid);
                                    _verticalDisplayTabs.push_back(entry.tab);
                                    _verticalDisplayHeaders.emplace_back();
                                    appendCapturedRefRows(entry.tab.get(), true);
                                }
                            }
                        }
                    }
                    else
                    {
                        for (const auto& row : groupRows)
                        {
                            auto& entry = _verticalTabEntries[row.entryIndex];
                            entry.refresh(true);
                            lvItems.Append(entry.rootGrid);
                            _verticalDisplayTabs.push_back(entry.tab);
                            _verticalDisplayHeaders.emplace_back();
                            appendCapturedRefRows(entry.tab.get(), true);
                        }
                    }
                }
            }

            if (_sidebarGroupMode == SidebarGroupMode::BySwarmIssue)
            {
                const std::wstring defaultRepo = _ghSelectedRepo.empty() ? L"WillEastbury/SmoofOS" : _ghSelectedRepo;
                const auto cacheKey = toLowerSidebar(defaultRepo);
                _EnsureOpenGitHubCacheForRepo(defaultRepo);
                const auto cacheIt = _ghOpenCache.find(cacheKey);
                std::unordered_set<int> referencedNums;
                for (uint32_t ti = 0; ti < _tabs.Size(); ++ti)
                {
                    if (auto t = _GetTabImpl(_tabs.GetAt(ti)))
                    {
                        const std::wstring wIss{ t->GetWorkingIssue() };
                        if (const auto hp = wIss.find(L'#'); hp != std::wstring::npos)
                        {
                            const int n = _wtoi(wIss.c_str() + hp + 1);
                            if (n > 0) referencedNums.insert(n);
                        }
                        for (const auto& r : t->GetCapturedGitHubRefs())
                        {
                            referencedNums.insert(r.number);
                        }
                    }
                }

                std::vector<GitHubCliHelper::GhItem> unassigned;
                if (cacheIt != _ghOpenCache.end())
                {
                    for (const auto& kv : cacheIt->second.openIssues)
                    {
                        if (referencedNums.find(kv.first) == referencedNums.end())
                        {
                            unassigned.push_back(kv.second);
                        }
                    }
                    std::sort(unassigned.begin(), unassigned.end(), [](const auto& a, const auto& b) {
                        return a.number > b.number;
                    });
                    if (unassigned.size() > 25) unassigned.resize(25);
                }

                const std::wstring unKey = L"__UNASSIGNED_OPEN_ISSUES__";
                const bool unCollapsed = (_collapsedSwarmIssues.find(unKey) != _collapsedSwarmIssues.end());
                auto uHdr = WUX::Controls::Grid();
                uHdr.Margin(WUX::ThicknessHelper::FromLengths(0, 6, 0, 1));
                uHdr.Padding(WUX::ThicknessHelper::FromLengths(5, 3, 5, 3));
                uHdr.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(4));
                uHdr.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(26, 245, 158, 11) });
                auto ut = WUX::Controls::TextBlock();
                ut.Text(winrt::hstring{ (unCollapsed ? L"\u25B8 " : L"\u25BE ") + std::wstring(L"Open Issues — No Agent Yet (") + std::to_wstring(unassigned.size()) + L")" });
                ut.FontSize(11);
                ut.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
                uHdr.Children().Append(ut);
                uHdr.Tapped([weakThis, unKey](auto&&, auto&&) {
                    if (auto p = weakThis.get())
                    {
                        if (p->_collapsedSwarmIssues.count(unKey)) p->_collapsedSwarmIssues.erase(unKey);
                        else p->_collapsedSwarmIssues.insert(unKey);
                        p->_RebuildVerticalTabSidebar();
                    }
                });
                lvItems.Append(uHdr);
                _verticalDisplayTabs.emplace_back();
                _verticalDisplayHeaders.emplace_back();

                if (!unCollapsed)
                {
                    if (cacheIt == _ghOpenCache.end() || !cacheIt->second.loaded)
                    {
                        auto loadingTxt = WUX::Controls::TextBlock();
                        loadingTxt.Text(L"  Loading open issues...");
                        loadingTxt.FontSize(10.5);
                        loadingTxt.Opacity(0.6);
                        lvItems.Append(loadingTxt);
                        _verticalDisplayTabs.emplace_back();
                        _verticalDisplayHeaders.emplace_back();
                    }
                    else
                    {
                        for (const auto& iss : unassigned)
                        {
                            auto card = WUX::Controls::StackPanel();
                            card.Spacing(3);
                            card.Margin(WUX::ThicknessHelper::FromLengths(8, 1, 2, 2));
                            card.Padding(WUX::ThicknessHelper::FromLengths(6, 4, 6, 4));
                            card.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(4));
                            card.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(14, 255, 255, 255) });

                            auto lt = WUX::Controls::TextBlock();
                            lt.Text(winrt::hstring{ L"#" + std::to_wstring(iss.number) + L" " + iss.title });
                            lt.FontSize(10.5);
                            lt.TextTrimming(WUX::TextTrimming::CharacterEllipsis);
                            lt.MaxLines(1);
                            card.Children().Append(lt);

                            auto ar = WUX::Controls::StackPanel();
                            ar.Orientation(WUX::Controls::Orientation::Horizontal);
                            ar.Spacing(4);
                            auto addCardBtn = [&ar](const wchar_t* label, Windows::UI::Color tint, std::function<void()> fn) {
                                auto b = WUX::Controls::Button();
                                b.Content(winrt::box_value(label));
                                b.FontSize(9.5);
                                b.Padding(WUX::ThicknessHelper::FromLengths(6, 1, 6, 1));
                                b.MinHeight(20);
                                b.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(40, tint.R, tint.G, tint.B) });
                                b.BorderThickness(WUX::ThicknessHelper::FromUniformLength(0));
                                b.Click([fn = std::move(fn)](auto&&, auto&&) { fn(); });
                                ar.Children().Append(b);
                            };
                            addCardBtn(L"Web", Windows::UI::ColorHelper::FromArgb(255, 56, 189, 248), [weakThis, iss]() {
                                if (auto p = weakThis.get())
                                {
                                    std::wstring sw;
                                    for (const auto& lbl : iss.labels)
                                    {
                                        const auto low = toLowerSidebar(lbl.name);
                                        if (low.rfind(L"swarm:", 0) == 0)
                                        {
                                            sw = AgentSessionEnumerator::detail::TrimW(lbl.name.substr(6));
                                            if (!sw.empty()) break;
                                        }
                                    }
                                    const std::wstring ns = std::to_wstring(iss.number);
                                    p->_CreateWebViewTab(winrt::hstring{ iss.url }, winrt::hstring{ L"Issue #" + ns }, L"#" + ns, sw);
                                }
                            });
                            addCardBtn(L"Discuss GPT", Windows::UI::ColorHelper::FromArgb(255, 16, 163, 127), [weakThis, iss, defaultRepo]() {
                                if (auto p = weakThis.get())
                                {
                                    p->_ghSelectedRepo = defaultRepo;
                                    p->_ChatAboutGitHubItem(iss);
                                }
                            });
                            addCardBtn(L"+ Agent", Windows::UI::ColorHelper::FromArgb(255, 168, 85, 247), [weakThis, iss, defaultRepo]() {
                                if (auto p = weakThis.get())
                                {
                                    p->_ghSelectedRepo = defaultRepo;
                                    p->_SpinUpAgentForGitHubItem(iss);
                                }
                            });
                            card.Children().Append(ar);
                            lvItems.Append(card);
                            _verticalDisplayTabs.emplace_back();
                            _verticalDisplayHeaders.emplace_back();
                        }
                    }
                }
            }

            if (auto toggleBtn = this->SidebarCollapseToggleButton())
            {
                toggleBtn.Content(winrt::box_value(anyExpanded ? L"\xE70D" : L"\xE76C"));
            }
        }

        if (!_isModalOverlayOpen)
        {
            _SyncVerticalTabSelection();
        }
    }

    void TerminalPage::_MoveSidebarGroup(const std::wstring& groupKey, int delta)
    {
        // Seed _sidebarGroupOrder from the currently displayed headers
        std::vector<std::wstring> current;
        for (const auto& h : _verticalDisplayHeaders)
        {
            if (!h.empty())
            {
                current.push_back(h);
            }
        }
        if (current.size() < 2)
        {
            return;
        }
        _sidebarGroupOrder = std::move(current);
        auto it = std::find(_sidebarGroupOrder.begin(), _sidebarGroupOrder.end(), groupKey);
        if (it == _sidebarGroupOrder.end())
        {
            return;
        }
        const int idx = gsl::narrow_cast<int>(it - _sidebarGroupOrder.begin());
        const int target = idx + delta;
        if (target < 0 || target >= gsl::narrow_cast<int>(_sidebarGroupOrder.size()))
        {
            return;
        }
        std::swap(_sidebarGroupOrder[static_cast<size_t>(idx)], _sidebarGroupOrder[static_cast<size_t>(target)]);
        _SaveSidebarPreferences();
        _RebuildVerticalTabSidebar();
    }

    void TerminalPage::_MoveTabInSidebar(const winrt::com_ptr<Tab>& tabImpl, int delta)
    {
        if (!tabImpl)
        {
            return;
        }
        const auto currentIdxOpt = _GetTabIndex(*tabImpl);
        if (!currentIdxOpt)
        {
            return;
        }
        const uint32_t currentIdx = *currentIdxOpt;

        // If grouped & manual sort, swap with nearest sibling in the same displayed group
        if (_sidebarGroupMode != SidebarGroupMode::Flat && _sidebarSortMode == SidebarSortMode::Manual)
        {
            int dispIdx = -1;
            for (size_t i = 0; i < _verticalDisplayTabs.size(); ++i)
            {
                if (auto t = _verticalDisplayTabs[i].get(); t && t.get() == tabImpl.get())
                {
                    dispIdx = gsl::narrow_cast<int>(i);
                    break;
                }
            }
            if (dispIdx >= 0)
            {
                const int neighborDisp = dispIdx + delta;
                if (neighborDisp >= 0 &&
                    neighborDisp < gsl::narrow_cast<int>(_verticalDisplayTabs.size()) &&
                    _verticalDisplayHeaders[static_cast<size_t>(neighborDisp)].empty())
                {
                    if (auto neighborTab = _verticalDisplayTabs[static_cast<size_t>(neighborDisp)].get())
                    {
                        if (auto neighborIdxOpt = _GetTabIndex(*neighborTab))
                        {
                            _TryMoveTab(currentIdx, gsl::narrow_cast<int32_t>(*neighborIdxOpt));
                            return;
                        }
                    }
                }
            }
        }

        const int32_t targetIdx = gsl::narrow_cast<int32_t>(currentIdx) + delta;
        if (targetIdx >= 0 && targetIdx < gsl::narrow_cast<int32_t>(_tabs.Size()))
        {
            _TryMoveTab(currentIdx, targetIdx);
        }
    }

    void TerminalPage::_OnSidebarGroupByChanged(const IInspectable& /*sender*/, const WUX::Controls::SelectionChangedEventArgs& /*args*/)
    {
        if (_initializingSidebarControls)
        {
            return;
        }
        if (auto combo = this->SidebarGroupByCombo())
        {
            const int idx = combo.SelectedIndex();
            if (idx >= 0 && idx <= 4)
            {
                _sidebarGroupMode = static_cast<SidebarGroupMode>(idx);
                _sidebarGroupOrder.clear();
                _SaveSidebarPreferences();
                if (_sidebarGroupMode == SidebarGroupMode::BySwarmIssue)
                {
                    _EnsureOpenGitHubCacheForRepo(_ghSelectedRepo);
                }
                _RebuildVerticalTabSidebar();
            }
        }
    }

    void TerminalPage::_OnSidebarSortByChanged(const IInspectable& /*sender*/, const WUX::Controls::SelectionChangedEventArgs& /*args*/)
    {
        if (_initializingSidebarControls)
        {
            return;
        }
        if (auto combo = this->SidebarSortByCombo())
        {
            const int idx = combo.SelectedIndex();
            if (idx >= 0 && idx <= 4)
            {
                _sidebarSortMode = static_cast<SidebarSortMode>(idx);
                _SaveSidebarPreferences();
                _RebuildVerticalTabSidebar();
            }
        }
    }

    void TerminalPage::_OnSidebarCollapseToggleClick(const IInspectable& /*sender*/, const WUX::RoutedEventArgs& /*args*/)
    {
        if (_sidebarGroupMode == SidebarGroupMode::Flat)
        {
            return;
        }
        bool anyExpanded = false;
        std::vector<std::wstring> headers;
        for (const auto& h : _verticalDisplayHeaders)
        {
            if (!h.empty())
            {
                headers.push_back(h);
                if (_collapsedSidebarGroups.find(h) == _collapsedSidebarGroups.end())
                {
                    anyExpanded = true;
                }
            }
        }
        if (anyExpanded)
        {
            for (const auto& h : headers)
            {
                _collapsedSidebarGroups.insert(h);
            }
        }
        else
        {
            _collapsedSidebarGroups.clear();
        }
        _RebuildVerticalTabSidebar();
    }

    void TerminalPage::_CloseModalOverlay()
    {
        if (auto host = this->ModalOverlayHost())
        {
            host.Children().Clear();
            host.Visibility(WUX::Visibility::Collapsed);
        }
        _isModalOverlayOpen = false;
        WebViewPaneContent::SetOverlaySuppressed(false);
        _FocusCurrentTab(false);
    }

    void TerminalPage::_ShowModalOverlay(const winrt::hstring& title,
                                         const WUX::UIElement& body,
                                         const winrt::hstring& primaryText,
                                         std::function<void()> onPrimary,
                                         const winrt::hstring& secondaryText,
                                         std::function<void()> onSecondary,
                                         const winrt::hstring& closeText,
                                         const WUX::Controls::Control& initialFocus,
                                         WUX::Controls::Button* outPrimaryButton)
    {
        auto host = this->ModalOverlayHost();
        if (!host)
        {
            return;
        }

        host.Children().Clear();

        // Pick crisp card colors that match the active theme
        bool isLight = false;
        if (_settings)
        {
            const auto theme = _settings.GlobalSettings().CurrentTheme();
            if (theme && theme.RequestedTheme() == WUX::ElementTheme::Light)
            {
                isLight = true;
            }
        }
        const auto cardBg = isLight ? Windows::UI::ColorHelper::FromArgb(255, 248, 248, 248)
                                    : Windows::UI::ColorHelper::FromArgb(255, 36, 36, 40);
        const auto cardBorder = isLight ? Windows::UI::ColorHelper::FromArgb(255, 200, 200, 205)
                                        : Windows::UI::ColorHelper::FromArgb(255, 78, 78, 86);
        const auto fgColor = isLight ? Windows::UI::Colors::Black()
                                     : Windows::UI::Colors::White();

        auto card = WUX::Controls::Border();
        card.Background(WUX::Media::SolidColorBrush{ cardBg });
        card.BorderBrush(WUX::Media::SolidColorBrush{ cardBorder });
        card.BorderThickness(WUX::ThicknessHelper::FromUniformLength(1));
        card.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(8));
        card.Padding(WUX::ThicknessHelper::FromUniformLength(20));
        card.HorizontalAlignment(WUX::HorizontalAlignment::Center);
        card.VerticalAlignment(WUX::VerticalAlignment::Center);
        card.MaxWidth(640);
        card.MaxHeight(680);
        card.RequestedTheme(isLight ? WUX::ElementTheme::Light : WUX::ElementTheme::Dark);

        auto layout = WUX::Controls::Grid();
        WUX::Controls::RowDefinition rTitle, rBody, rButtons;
        rTitle.Height(WUX::GridLengthHelper::Auto());
        rBody.Height(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
        rButtons.Height(WUX::GridLengthHelper::Auto());
        layout.RowDefinitions().Append(rTitle);
        layout.RowDefinitions().Append(rBody);
        layout.RowDefinitions().Append(rButtons);

        auto titleBlock = WUX::Controls::TextBlock();
        titleBlock.Text(title);
        titleBlock.FontSize(18);
        titleBlock.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
        titleBlock.Foreground(WUX::Media::SolidColorBrush{ fgColor });
        titleBlock.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 0, 12));
        WUX::Controls::Grid::SetRow(titleBlock, 0);
        layout.Children().Append(titleBlock);

        auto scroller = WUX::Controls::ScrollViewer();
        scroller.VerticalScrollBarVisibility(WUX::Controls::ScrollBarVisibility::Auto);
        scroller.HorizontalScrollBarVisibility(WUX::Controls::ScrollBarVisibility::Disabled);
        scroller.Content(body);
        WUX::Controls::Grid::SetRow(scroller, 1);
        layout.Children().Append(scroller);

        auto btnPanel = WUX::Controls::StackPanel();
        btnPanel.Orientation(WUX::Controls::Orientation::Horizontal);
        btnPanel.HorizontalAlignment(WUX::HorizontalAlignment::Right);
        btnPanel.Spacing(8);
        btnPanel.Margin(WUX::ThicknessHelper::FromLengths(0, 16, 0, 0));

        auto weakThis = get_weak();

        if (!primaryText.empty())
        {
            auto primaryBtn = WUX::Controls::Button();
            primaryBtn.Content(winrt::box_value(primaryText));
            primaryBtn.MinWidth(88);
            primaryBtn.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(255, 0, 120, 212) });
            primaryBtn.Foreground(WUX::Media::SolidColorBrush{ Windows::UI::Colors::White() });
            primaryBtn.Click([weakThis, onPrimary = std::move(onPrimary)](auto&&, auto&&) {
                if (onPrimary)
                {
                    onPrimary();
                }
                if (auto p = weakThis.get())
                {
                    p->_CloseModalOverlay();
                }
            });
            btnPanel.Children().Append(primaryBtn);
            if (outPrimaryButton)
            {
                *outPrimaryButton = primaryBtn;
            }
        }

        if (!secondaryText.empty())
        {
            auto secondaryBtn = WUX::Controls::Button();
            secondaryBtn.Content(winrt::box_value(secondaryText));
            secondaryBtn.MinWidth(88);
            secondaryBtn.Click([weakThis, onSecondary = std::move(onSecondary)](auto&&, auto&&) {
                if (onSecondary)
                {
                    onSecondary();
                }
                if (auto p = weakThis.get())
                {
                    p->_CloseModalOverlay();
                }
            });
            btnPanel.Children().Append(secondaryBtn);
        }

        if (!closeText.empty())
        {
            auto closeBtn = WUX::Controls::Button();
            closeBtn.Content(winrt::box_value(closeText));
            closeBtn.MinWidth(88);
            closeBtn.Click([weakThis](auto&&, auto&&) {
                if (auto p = weakThis.get())
                {
                    p->_CloseModalOverlay();
                }
            });
            btnPanel.Children().Append(closeBtn);
        }

        WUX::Controls::Grid::SetRow(btnPanel, 2);
        layout.Children().Append(btnPanel);

        card.Child(layout);

        card.KeyDown([weakThis](auto&&, const WUX::Input::KeyRoutedEventArgs& e) {
            if (e.Key() == Windows::System::VirtualKey::Escape)
            {
                if (auto p = weakThis.get())
                {
                    p->_CloseModalOverlay();
                }
                e.Handled(true);
            }
        });

        host.Children().Append(card);
        host.Visibility(WUX::Visibility::Visible);
        _isModalOverlayOpen = true;
        WebViewPaneContent::SetOverlaySuppressed(true);

        if (initialFocus)
        {
            Dispatcher().RunAsync(CoreDispatcherPriority::Low, [initialFocus]() {
                initialFocus.Focus(WUX::FocusState::Programmatic);
                if (auto tb = initialFocus.try_as<WUX::Controls::TextBox>())
                {
                    tb.SelectAll();
                }
            });
        }
    }

    void TerminalPage::_ShowTabRenameMetadataDialog(winrt::com_ptr<Tab> tabImpl)
    {
        if (!tabImpl)
        {
            return;
        }
        auto weakThis = get_weak();
        auto weakTab = tabImpl->get_weak();

        Dispatcher().RunAsync(CoreDispatcherPriority::Normal, [weakThis, weakTab]() {
            auto page = weakThis.get();
            auto t = weakTab.get();
            if (!page || !t)
            {
                return;
            }

            auto panel = WUX::Controls::StackPanel();
            panel.Spacing(8);
            panel.MinWidth(400);

            auto titleLabel = WUX::Controls::TextBlock();
            titleLabel.Text(L"Title override (leave blank for automatic title):");
            panel.Children().Append(titleLabel);

            auto titleBox = WUX::Controls::TextBox();
            titleBox.Text(t->GetTabText());
            titleBox.PlaceholderText(t->Title());
            panel.Children().Append(titleBox);

            auto issueLabel = WUX::Controls::TextBlock();
            issueLabel.Text(L"GitHub issue:");
            panel.Children().Append(issueLabel);

            auto issueBox = WUX::Controls::TextBox();
            issueBox.Text(t->GetWorkingIssue());
            issueBox.PlaceholderText(L"#123 or repo#123");
            panel.Children().Append(issueBox);

            auto folderLabel = WUX::Controls::TextBlock();
            folderLabel.Text(L"Working folder override:");
            panel.Children().Append(folderLabel);

            auto folderBox = WUX::Controls::TextBox();
            folderBox.Text(t->GetWorkingFolderOverride());
            folderBox.PlaceholderText(t->GetEffectiveWorkingFolder());
            panel.Children().Append(folderBox);

            auto agentLabel = WUX::Controls::TextBlock();
            agentLabel.Text(L"Agent / command override:");
            panel.Children().Append(agentLabel);

            auto agentBox = WUX::Controls::TextBox();
            agentBox.Text(t->GetAgentCommandOverride());
            agentBox.PlaceholderText(t->GetEffectiveAgentCommand());
            panel.Children().Append(agentBox);

            auto groupLabel = WUX::Controls::TextBlock();
            groupLabel.Text(L"Group / Swarm:");
            panel.Children().Append(groupLabel);

            auto groupBox = WUX::Controls::TextBox();
            groupBox.Text(t->GetGroupName());
            groupBox.PlaceholderText(L"e.g. Swarm A, Release 1.0, Backend");
            panel.Children().Append(groupBox);

            auto applySave = [weakTab, titleBox, issueBox, folderBox, agentBox, groupBox]() {
                if (auto tab = weakTab.get())
                {
                    const auto newTitle = titleBox.Text();
                    if (!newTitle.empty())
                    {
                        tab->SetTabText(newTitle);
                    }
                    else
                    {
                        tab->ResetTabText();
                    }
                    tab->SetTabMetadata(issueBox.Text(), folderBox.Text(), agentBox.Text(), groupBox.Text());
                }
            };

            auto onEnterKey = [weakThis, applySave](auto&&, const WUX::Input::KeyRoutedEventArgs& e) {
                if (e.Key() == Windows::System::VirtualKey::Enter)
                {
                    applySave();
                    if (auto p = weakThis.get())
                    {
                        p->_CloseModalOverlay();
                    }
                    e.Handled(true);
                }
            };
            titleBox.KeyDown(onEnterKey);
            issueBox.KeyDown(onEnterKey);
            folderBox.KeyDown(onEnterKey);
            agentBox.KeyDown(onEnterKey);
            groupBox.KeyDown(onEnterKey);

            auto onReset = [weakTab]() {
                if (auto tab = weakTab.get())
                {
                    tab->ResetTabText();
                    tab->ResetTabMetadata();
                }
            };

            page->_ShowModalOverlay(L"Rename Tab & Set Metadata",
                                    panel,
                                    L"Save",
                                    applySave,
                                    L"Reset",
                                    onReset,
                                    L"Cancel",
                                    titleBox);
        });
    }

    // Vertical tab sidebar: remove entry and rebuild grouped view
    void TerminalPage::_RemoveVerticalTabEntry(uint32_t /*index*/)
    {
        if (!_verticalTabListView)
        {
            return;
        }
        // Keep only entries still present in _tabs
        std::unordered_set<Tab*> liveTabs;
        for (uint32_t i = 0; i < _tabs.Size(); ++i)
        {
            if (auto t = _GetTabImpl(_tabs.GetAt(i)))
            {
                liveTabs.insert(t.get());
            }
        }
        for (auto it = _expandedTabPrRefs.begin(); it != _expandedTabPrRefs.end();)
        {
            if (liveTabs.find(*it) == liveTabs.end()) it = _expandedTabPrRefs.erase(it);
            else ++it;
        }
        for (auto it = _expandedTabIssueRefs.begin(); it != _expandedTabIssueRefs.end();)
        {
            if (liveTabs.find(*it) == liveTabs.end()) it = _expandedTabIssueRefs.erase(it);
            else ++it;
        }
        _verticalTabEntries.erase(
            std::remove_if(_verticalTabEntries.begin(), _verticalTabEntries.end(), [&liveTabs](const VerticalTabEntry& e) {
                auto t = e.tab.get();
                return !t || liveTabs.find(t.get()) == liveTabs.end();
            }),
            _verticalTabEntries.end());

        _RebuildVerticalTabSidebar();
    }

    // Vertical tab sidebar: update the title at the given index
    void TerminalPage::_UpdateVerticalTabTitle(uint32_t index, const winrt::hstring& title)
    {
        if (_verticalTabListView && index < _verticalTabListView.Items().Size())
        {
            if (auto itemGrid = _verticalTabListView.Items().GetAt(index).try_as<WUX::Controls::Grid>())
            {
                for (auto&& child : itemGrid.Children())
                {
                    if (auto tb = child.try_as<WUX::Controls::TextBlock>())
                    {
                        tb.Text(title);
                        break;
                    }
                }
            }
        }
    }

    // Vertical tab sidebar: close a tab by index
    void TerminalPage::_OnVerticalTabCloseClick(uint32_t tabIndex)
    {
        if (tabIndex < _tabs.Size())
        {
            auto tab = _tabs.GetAt(tabIndex);
            if (auto tabImpl = _GetTabImpl(tab))
            {
                _HandleCloseTabRequested(*tabImpl);
            }
        }
    }

    // Vertical tab sidebar: selection changed handler (supports accordion headers + tabs)
    void TerminalPage::_OnVerticalTabSelectionChanged(const IInspectable& /*sender*/, const WUX::Controls::SelectionChangedEventArgs& /*eventArgs*/)
    {
        if (_syncingTabSelection || _removing || _rearranging || _rebuildingSidebar)
        {
            return;
        }

        const auto selectedIndex = _verticalTabListView.SelectedIndex();
        if (selectedIndex < 0)
        {
            return;
        }
        const auto idx = static_cast<size_t>(selectedIndex);
        if (idx < _verticalDisplayHeaders.size() && !_verticalDisplayHeaders[idx].empty())
        {
            // Clicked an accordion group header — toggle collapse/expand
            const auto groupKey = _verticalDisplayHeaders[idx];
            if (_collapsedSidebarGroups.find(groupKey) != _collapsedSidebarGroups.end())
            {
                _collapsedSidebarGroups.erase(groupKey);
            }
            else
            {
                _collapsedSidebarGroups.insert(groupKey);
            }
            _RebuildVerticalTabSidebar();
            return;
        }

        if (idx < _verticalDisplayTabs.size())
        {
            if (auto t = _verticalDisplayTabs[idx].get())
            {
                if (auto tabIdx = _GetTabIndex(*t))
                {
                    _syncingTabSelection = true;
                    _SelectTab(*tabIdx);
                    _syncingTabSelection = false;
                }
            }
        }
    }

    // Vertical tab sidebar: new tab button click handler
    void TerminalPage::_OnVerticalNewTabButtonClick(const IInspectable& /*sender*/, const WUX::RoutedEventArgs& /*eventArgs*/)
    {
        _OpenNewTerminalViaDropdown(Settings::Model::NewTerminalArgs());
    }

    // Vertical tab sidebar: settings button click handler
    void TerminalPage::_OnVerticalSettingsButtonClick(const IInspectable& /*sender*/, const WUX::RoutedEventArgs& /*eventArgs*/)
    {
        OpenSettingsUI();
    }

    // Sidebar resize: pointer pressed — start tracking
    void TerminalPage::_OnSidebarResizePointerPressed(const IInspectable& sender, const WUX::Input::PointerRoutedEventArgs& args)
    {
        _sidebarResizing = true;
        auto sidebar = this->VerticalTabSidebar();
        _sidebarResizeStartWidth = sidebar.Width();
        _sidebarResizeStartX = args.GetCurrentPoint(this->Root()).Position().X;
        if (auto border = sender.try_as<WUX::UIElement>())
        {
            border.CapturePointer(args.Pointer());
        }
        args.Handled(true);
    }

    // Sidebar resize: pointer moved — adjust width
    void TerminalPage::_OnSidebarResizePointerMoved(const IInspectable& /*sender*/, const WUX::Input::PointerRoutedEventArgs& args)
    {
        if (!_sidebarResizing)
            return;

        auto currentX = args.GetCurrentPoint(this->Root()).Position().X;
        auto delta = currentX - _sidebarResizeStartX;

        // When sidebar is on the right, dragging left increases width
        const auto tabPos = _settings.GlobalSettings().TabPosition();
        if (tabPos == TabPosition::Right)
        {
            delta = -delta;
        }

        auto newWidth = std::clamp(_sidebarResizeStartWidth + delta, 48.0, 400.0);
        this->VerticalTabSidebar().Width(newWidth);
        args.Handled(true);
    }

    // Sidebar resize: pointer released — stop tracking
    void TerminalPage::_OnSidebarResizePointerReleased(const IInspectable& sender, const WUX::Input::PointerRoutedEventArgs& args)
    {
        _sidebarResizing = false;
        if (auto border = sender.try_as<WUX::UIElement>())
        {
            border.ReleasePointerCapture(args.Pointer());
        }
        args.Handled(true);
    }

    // Sidebar resize: show resize cursor on hover
    void TerminalPage::_OnSidebarResizePointerEntered(const IInspectable& /*sender*/, const WUX::Input::PointerRoutedEventArgs& /*args*/)
    {
        Windows::UI::Core::CoreWindow::GetForCurrentThread().PointerCursor(
            Windows::UI::Core::CoreCursor{ Windows::UI::Core::CoreCursorType::SizeWestEast, 0 });
    }

    // Sidebar resize: restore default cursor on leave
    void TerminalPage::_OnSidebarResizePointerExited(const IInspectable& /*sender*/, const WUX::Input::PointerRoutedEventArgs& /*args*/)
    {
        if (!_sidebarResizing)
        {
            Windows::UI::Core::CoreWindow::GetForCurrentThread().PointerCursor(
                Windows::UI::Core::CoreCursor{ Windows::UI::Core::CoreCursorType::Arrow, 0 });
        }
    }

    void TerminalPage::_ApplyTabPosition()
    {
        const auto tabPos = _settings.GlobalSettings().TabPosition();
        auto sidebar = this->VerticalTabSidebar();
        auto grip = this->SidebarResizeGrip();

        if (tabPos == TabPosition::Top)
        {
            // Top mode: hide sidebar/grip, show TabRow normally
            if (sidebar)
            {
                sidebar.Visibility(WUX::Visibility::Collapsed);
            }
            if (grip)
            {
                grip.Visibility(WUX::Visibility::Collapsed);
            }
            if (_tabRow)
            {
                _tabRow.ClearValue(WUX::FrameworkElement::HeightProperty());
                _tabRow.Opacity(1);
                _tabRow.IsHitTestVisible(true);
            }
            // Hide left and right sidebar columns
            this->LeftSidebarColumn().Width(WUX::GridLengthHelper::FromPixels(0));
            this->RightSidebarColumn().Width(WUX::GridLengthHelper::FromPixels(0));
        }
        else
        {
            // Left or Right mode: show sidebar, hide TabRow
            if (_tabRow)
            {
                _tabRow.Height(0);
                _tabRow.Opacity(0);
                _tabRow.IsHitTestVisible(false);
            }

            if (tabPos == TabPosition::Left)
            {
                // Sidebar in column 2 (left of content, right of activity rail + flyout)
                WUX::Controls::Grid::SetColumn(sidebar, 2);
                WUX::Controls::Grid::SetColumn(grip, 2);
                grip.HorizontalAlignment(WUX::HorizontalAlignment::Right);
                this->LeftSidebarColumn().Width(WUX::GridLengthHelper::Auto());
                this->RightSidebarColumn().Width(WUX::GridLengthHelper::FromPixels(0));
            }
            else // Right
            {
                // Sidebar in column 4 (right)
                WUX::Controls::Grid::SetColumn(sidebar, 4);
                WUX::Controls::Grid::SetColumn(grip, 4);
                grip.HorizontalAlignment(WUX::HorizontalAlignment::Left);
                this->LeftSidebarColumn().Width(WUX::GridLengthHelper::FromPixels(0));
                this->RightSidebarColumn().Width(WUX::GridLengthHelper::Auto());
            }

            if (sidebar)
            {
                sidebar.Visibility(WUX::Visibility::Visible);
            }
            if (grip)
            {
                grip.Visibility(WUX::Visibility::Visible);
            }
        }
    }

    void TerminalPage::_OnNewAgentButtonClick(const IInspectable& /*sender*/, const WUX::RoutedEventArgs& /*eventArgs*/)
    {
        _ShowNewAgentLauncherDialog();
    }

    void TerminalPage::_ShowNewAgentLauncherDialog(std::optional<NewAgentPrefill> prefill)
    {
        auto weakThis = get_weak();

        Dispatcher().RunAsync(CoreDispatcherPriority::Normal, [weakThis, prefill = std::move(prefill)]() {
            auto self = weakThis.get();
            if (!self)
                return;

            struct ProfileChoice
            {
                Profile profile{ nullptr };
                std::wstring agentShort;
                std::wstring displayName;
            };

            auto detectAgentFromText = [](std::wstring_view text) -> std::wstring {
                const auto lower = toLowerSidebar(text);
                if (lower.find(L"grok") != std::wstring::npos) return L"grok";
                if (lower.find(L"antigravity") != std::wstring::npos ||
                    lower.find(L"agy.exe") != std::wstring::npos ||
                    lower == L"agy" ||
                    lower.find(L"agy ") != std::wstring::npos ||
                    lower.find(L"\\agy") != std::wstring::npos ||
                    lower.find(L"/agy") != std::wstring::npos)
                {
                    return L"agy";
                }
                if (lower.find(L"opencode") != std::wstring::npos) return L"opencode";
                if (lower.find(L"codex") != std::wstring::npos) return L"codex";
                if (lower.find(L"copilot") != std::wstring::npos) return L"copilot";
                if (lower.find(L"claude") != std::wstring::npos) return L"claude";
                return {};
            };

            auto profiles = std::make_shared<std::vector<ProfileChoice>>();
            if (self->_settings)
            {
                for (const auto& p : self->_settings.ActiveProfiles())
                {
                    const std::wstring pName{ p.Name() };
                    const std::wstring pCmd{ p.Commandline() };
                    std::wstring agent = detectAgentFromText(pCmd);
                    if (agent.empty())
                    {
                        agent = detectAgentFromText(pName);
                    }
                    ProfileChoice ch{};
                    ch.profile = p;
                    ch.agentShort = agent;
                    ch.displayName = agent.empty() ? pName : (pName + L" (" + agent + L")");
                    profiles->push_back(std::move(ch));
                }
            }
            // Ensure Claude Code is always selectable even if no dedicated profile exists yet
            const bool hasClaudeProfile = std::any_of(profiles->begin(), profiles->end(), [](const ProfileChoice& c) {
                return c.agentShort == L"claude";
            });
            if (!hasClaudeProfile && self->_settings)
            {
                auto fallbackProfile = self->_settings.FindProfile(self->_settings.GlobalSettings().DefaultProfile());
                if (!fallbackProfile && self->_settings.ActiveProfiles().Size() > 0)
                {
                    fallbackProfile = self->_settings.ActiveProfiles().GetAt(0);
                }
                if (fallbackProfile)
                {
                    ProfileChoice ch{};
                    ch.profile = fallbackProfile;
                    ch.agentShort = L"claude";
                    ch.displayName = L"Claude Code (claude)";
                    profiles->push_back(std::move(ch));
                }
            }
            // Sort recognized agent profiles to the top
            std::stable_sort(profiles->begin(), profiles->end(), [](const ProfileChoice& a, const ProfileChoice& b) {
                const bool aIsAgent = !a.agentShort.empty();
                const bool bIsAgent = !b.agentShort.empty();
                if (aIsAgent != bIsAgent) return aIsAgent;
                return toLowerSidebar(a.displayName) < toLowerSidebar(b.displayName);
            });

            auto repos = std::make_shared<std::vector<AgentSessionEnumerator::RepoInfo>>(
                AgentSessionEnumerator::EnumerateSourceGitRepos(L"C:\\source"));

            auto existingSwarms = std::make_shared<std::vector<std::wstring>>();
            {
                std::unordered_set<std::wstring> seenSwarmLow;
                auto addSwarm = [&existingSwarms, &seenSwarmLow](const std::wstring& raw) {
                    const std::wstring trimmed = AgentSessionEnumerator::detail::TrimW(raw);
                    if (!trimmed.empty() && seenSwarmLow.insert(toLowerSidebar(trimmed)).second)
                    {
                        existingSwarms->push_back(trimmed);
                    }
                };
                for (uint32_t i = 0; i < self->_tabs.Size(); ++i)
                {
                    if (auto tabImpl = _GetTabImpl(self->_tabs.GetAt(i)))
                    {
                        addSwarm(std::wstring{ tabImpl->GetGroupName() });
                    }
                }
                for (const auto& rec : self->_pendingManagedRestores)
                {
                    addSwarm(rec.swarmGroup);
                }
                for (const auto& sw : self->_customSwarms)
                {
                    addSwarm(sw);
                }
                std::sort(existingSwarms->begin(), existingSwarms->end(), [](const std::wstring& a, const std::wstring& b) {
                    return toLowerSidebar(a) < toLowerSidebar(b);
                });
            }
            const int32_t newSwarmIdx = gsl::narrow_cast<int32_t>(existingSwarms->size()) + 1;

            auto panel = WUX::Controls::StackPanel();
            panel.Spacing(8);
            panel.MinWidth(520);

            // Profile selector
            auto profileLabel = WUX::Controls::TextBlock();
            profileLabel.Text(L"Agent / Profile:");
            panel.Children().Append(profileLabel);

            auto profileCombo = WUX::Controls::ComboBox();
            profileCombo.HorizontalAlignment(WUX::HorizontalAlignment::Stretch);
            for (const auto& ch : *profiles)
            {
                profileCombo.Items().Append(winrt::box_value(winrt::hstring{ ch.displayName }));
            }
            if (!profiles->empty())
            {
                profileCombo.SelectedIndex(0);
            }
            panel.Children().Append(profileCombo);

            // Git repo selector (C:\source\*)
            auto repoLabel = WUX::Controls::TextBlock();
            repoLabel.Text(L"Repository (C:\\source\\):");
            panel.Children().Append(repoLabel);

            auto repoCombo = WUX::Controls::ComboBox();
            repoCombo.HorizontalAlignment(WUX::HorizontalAlignment::Stretch);
            int32_t defaultRepoIdx = 0;
            const std::wstring targetRepo = (prefill && !prefill->repoName.empty())
                                                ? toLowerSidebar(prefill->repoName)
                                                : std::wstring{ L"smoofos" };
            bool matchedTargetRepo = false;
            for (size_t i = 0; i < repos->size(); ++i)
            {
                const auto& r = (*repos)[i];
                std::wstring label = r.name + (r.hasAgentsMd ? L"  [AGENTS.md]" : L"");
                repoCombo.Items().Append(winrt::box_value(winrt::hstring{ label }));
                const auto lowerName = toLowerSidebar(r.name);
                if (lowerName == targetRepo)
                {
                    defaultRepoIdx = gsl::narrow_cast<int32_t>(i);
                    matchedTargetRepo = true;
                }
                else if (!matchedTargetRepo && lowerName == L"smoofos")
                {
                    defaultRepoIdx = gsl::narrow_cast<int32_t>(i);
                }
            }
            if (!repos->empty())
            {
                repoCombo.SelectedIndex(defaultRepoIdx);
            }
            panel.Children().Append(repoCombo);

            auto repoPathHint = WUX::Controls::TextBlock();
            repoPathHint.FontSize(11);
            repoPathHint.Opacity(0.65);
            if (!repos->empty())
            {
                repoPathHint.Text(winrt::hstring{ (*repos)[static_cast<size_t>(defaultRepoIdx)].fullPath });
            }
            else
            {
                repoPathHint.Text(L"No git repositories found under C:\\source\\");
            }
            panel.Children().Append(repoPathHint);

            // GitHub Issue #
            auto issueLabel = WUX::Controls::TextBlock();
            issueLabel.Text(L"GitHub Issue # (optional):");
            panel.Children().Append(issueLabel);

            auto issueBox = WUX::Controls::TextBox();
            issueBox.PlaceholderText(L"e.g. 935 or #935");
            panel.Children().Append(issueBox);

            // Initial instructions
            auto instrLabel = WUX::Controls::TextBlock();
            instrLabel.Text(L"Initial Instructions (sent on launch):");
            panel.Children().Append(instrLabel);

            auto instrBox = WUX::Controls::TextBox();
            instrBox.AcceptsReturn(true);
            instrBox.TextWrapping(WUX::TextWrapping::Wrap);
            instrBox.MinHeight(72);
            instrBox.MaxHeight(140);
            panel.Children().Append(instrBox);

            // Optional Metadata row: [Title | Group / Swarm]
            auto metaGrid = WUX::Controls::Grid();
            WUX::Controls::ColumnDefinition cTitle, cGroup;
            cTitle.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
            cGroup.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
            metaGrid.ColumnDefinitions().Append(cTitle);
            metaGrid.ColumnDefinitions().Append(cGroup);

            auto titleStack = WUX::Controls::StackPanel();
            titleStack.Spacing(4);
            titleStack.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 6, 0));
            auto titleLbl = WUX::Controls::TextBlock();
            titleLbl.Text(L"Tab Title (optional):");
            auto titleBox = WUX::Controls::TextBox();
            titleStack.Children().Append(titleLbl);
            titleStack.Children().Append(titleBox);
            WUX::Controls::Grid::SetColumn(titleStack, 0);
            metaGrid.Children().Append(titleStack);

            auto groupStack = WUX::Controls::StackPanel();
            groupStack.Spacing(4);
            groupStack.Margin(WUX::ThicknessHelper::FromLengths(6, 0, 0, 0));
            auto groupLbl = WUX::Controls::TextBlock();
            groupLbl.Text(L"Group / Swarm (optional):");
            auto groupCombo = WUX::Controls::ComboBox();
            groupCombo.HorizontalAlignment(WUX::HorizontalAlignment::Stretch);
            groupCombo.Items().Append(winrt::box_value(L"(None)"));
            for (const auto& sw : *existingSwarms)
            {
                groupCombo.Items().Append(winrt::box_value(winrt::hstring{ sw }));
            }
            groupCombo.Items().Append(winrt::box_value(L"+ New swarm..."));
            groupCombo.SelectedIndex(0);
            auto groupBox = WUX::Controls::TextBox();
            groupBox.PlaceholderText(L"e.g. Swarm A, Release 1.0");
            groupBox.Visibility(WUX::Visibility::Collapsed);
            groupStack.Children().Append(groupLbl);
            groupStack.Children().Append(groupCombo);
            groupStack.Children().Append(groupBox);
            WUX::Controls::Grid::SetColumn(groupStack, 1);
            metaGrid.Children().Append(groupStack);

            panel.Children().Append(metaGrid);

            auto yoloCheck = WUX::Controls::CheckBox();
            yoloCheck.Content(winrt::box_value(L"Auto-approve / YOLO"));
            yoloCheck.IsChecked(true);
            panel.Children().Append(yoloCheck);

            auto autoWorktreeCheck = WUX::Controls::CheckBox();
            autoWorktreeCheck.Content(winrt::box_value(L"Create / reuse isolated git worktree (<repo>-wt\\issue-<N>)"));
            autoWorktreeCheck.IsChecked(prefill && !prefill->issueNumber.empty());
            panel.Children().Append(autoWorktreeCheck);

            auto userToggledWt = std::make_shared<bool>(false);
            autoWorktreeCheck.Click([userToggledWt](auto&&, auto&&) {
                *userToggledWt = true;
            });

            auto userEditedInstructions = std::make_shared<bool>(false);
            auto updatingInstructions = std::make_shared<bool>(false);

            if (prefill)
            {
                if (!prefill->issueNumber.empty())
                {
                    issueBox.Text(winrt::hstring{ prefill->issueNumber });
                }
                if (!prefill->tabTitle.empty())
                {
                    titleBox.Text(winrt::hstring{ prefill->tabTitle });
                }
                if (!prefill->groupName.empty())
                {
                    const std::wstring trimmedGroup = AgentSessionEnumerator::detail::TrimW(prefill->groupName);
                    if (!trimmedGroup.empty())
                    {
                        const auto trimmedLow = toLowerSidebar(trimmedGroup);
                        int32_t matchIdx = -1;
                        for (size_t i = 0; i < existingSwarms->size(); ++i)
                        {
                            if (toLowerSidebar((*existingSwarms)[i]) == trimmedLow)
                            {
                                matchIdx = gsl::narrow_cast<int32_t>(i) + 1;
                                break;
                            }
                        }
                        if (matchIdx >= 1)
                        {
                            groupCombo.SelectedIndex(matchIdx);
                        }
                        else
                        {
                            groupCombo.SelectedIndex(newSwarmIdx);
                            groupBox.Text(winrt::hstring{ trimmedGroup });
                            groupBox.Visibility(WUX::Visibility::Visible);
                        }
                    }
                }
                if (!prefill->initialPrompt.empty())
                {
                    *updatingInstructions = true;
                    instrBox.Text(winrt::hstring{ prefill->initialPrompt });
                    *updatingInstructions = false;
                    *userEditedInstructions = true;
                }
            }

            auto syncDefaults = [repos, repoCombo, repoPathHint, issueBox, instrBox, titleBox, userEditedInstructions, updatingInstructions]() {
                const int rIdx = repoCombo.SelectedIndex();
                std::wstring repoName;
                if (rIdx >= 0 && static_cast<size_t>(rIdx) < repos->size())
                {
                    const auto& r = (*repos)[static_cast<size_t>(rIdx)];
                    repoName = r.name;
                    repoPathHint.Text(winrt::hstring{ r.fullPath });
                }

                const auto issueNorm = std::wstring{ Tab::NormalizeIssueLabel(issueBox.Text()) };
                std::wstring issueDigits = issueNorm;
                if (!issueDigits.empty() && issueDigits.front() == L'#')
                {
                    issueDigits = issueDigits.substr(1);
                }

                std::wstring autoTitle = repoName;
                if (!issueNorm.empty())
                {
                    if (!autoTitle.empty()) autoTitle += L" ";
                    autoTitle += issueNorm;
                }
                titleBox.PlaceholderText(winrt::hstring{ autoTitle });

                if (!*userEditedInstructions)
                {
                    *updatingInstructions = true;
                    if (!issueDigits.empty())
                    {
                        instrBox.Text(winrt::hstring{
                            L"Read AGENTS.md in this repository first, then pull GitHub issue #" + issueDigits +
                            L" (using gh issue view " + issueDigits +
                            L") and work on it following the method and rules defined in AGENTS.md." });
                    }
                    else
                    {
                        instrBox.Text(winrt::hstring{
                            L"Read AGENTS.md in this repository first and wait for instructions, "
                            L"following the workflow and rules defined in AGENTS.md." });
                    }
                    *updatingInstructions = false;
                }
            };

            syncDefaults();

            instrBox.TextChanged([userEditedInstructions, updatingInstructions](auto&&, auto&&) {
                if (!*updatingInstructions)
                {
                    *userEditedInstructions = true;
                }
            });

            repoCombo.SelectionChanged([syncDefaults](auto&&, auto&&) {
                syncDefaults();
            });

            auto userPickedGroup = std::make_shared<bool>(prefill && !prefill->groupName.empty());
            auto updatingGroup = std::make_shared<bool>(false);
            auto selectSwarmInDialog = [existingSwarms, groupCombo, groupBox, newSwarmIdx, updatingGroup](const std::wstring& rawSwarm) {
                const std::wstring trimmed = AgentSessionEnumerator::detail::TrimW(rawSwarm);
                if (trimmed.empty() || toLowerSidebar(trimmed) == L"ungrouped") return;
                *updatingGroup = true;
                const auto low = toLowerSidebar(trimmed);
                int32_t matchIdx = -1;
                for (size_t i = 0; i < existingSwarms->size(); ++i)
                {
                    if (toLowerSidebar((*existingSwarms)[i]) == low)
                    {
                        matchIdx = gsl::narrow_cast<int32_t>(i) + 1;
                        break;
                    }
                }
                if (matchIdx >= 1)
                {
                    groupCombo.SelectedIndex(matchIdx);
                    groupBox.Visibility(WUX::Visibility::Collapsed);
                }
                else
                {
                    groupCombo.SelectedIndex(newSwarmIdx);
                    groupBox.Text(winrt::hstring{ trimmed });
                    groupBox.Visibility(WUX::Visibility::Visible);
                }
                *updatingGroup = false;
            };

            groupCombo.SelectionChanged([groupCombo, groupBox, newSwarmIdx, userPickedGroup, updatingGroup](auto&&, auto&&) {
                if (!*updatingGroup)
                {
                    *userPickedGroup = true;
                }
                if (groupCombo.SelectedIndex() == newSwarmIdx)
                {
                    groupBox.Visibility(WUX::Visibility::Visible);
                    if (!*updatingGroup)
                    {
                        groupBox.Focus(WUX::FocusState::Programmatic);
                    }
                }
                else
                {
                    groupBox.Visibility(WUX::Visibility::Collapsed);
                }
            });

            issueBox.TextChanged([weakThis, syncDefaults, issueBox, autoWorktreeCheck, userToggledWt, userPickedGroup, selectSwarmInDialog](auto&&, auto&&) {
                const auto norm = std::wstring{ Tab::NormalizeIssueLabel(issueBox.Text()) };
                if (!*userToggledWt)
                {
                    autoWorktreeCheck.IsChecked(!norm.empty());
                }
                if (!*userPickedGroup && !norm.empty())
                {
                    std::wstring digits;
                    for (const wchar_t ch : norm)
                    {
                        if (ch >= L'0' && ch <= L'9') digits.push_back(ch);
                        else if (!digits.empty()) break;
                    }
                    if (!digits.empty())
                    {
                        if (auto p = weakThis.get())
                        {
                            const int num = _wtoi(digits.c_str());
                            if (num > 0)
                            {
                                const std::wstring found = p->_FindSwarmLabelForIssue(num);
                                if (!found.empty())
                                {
                                    selectSwarmInDialog(found);
                                }
                            }
                        }
                    }
                }
                syncDefaults();
            });

            auto onLaunch = [weakThis, profiles, repos, existingSwarms, profileCombo, repoCombo, issueBox, instrBox, titleBox, groupCombo, groupBox, newSwarmIdx, yoloCheck, autoWorktreeCheck]() {
                auto p = weakThis.get();
                if (!p) return;

                const int pIdx = profileCombo.SelectedIndex();
                const int rIdx = repoCombo.SelectedIndex();
                if (pIdx < 0 || static_cast<size_t>(pIdx) >= profiles->size() ||
                    rIdx < 0 || static_cast<size_t>(rIdx) >= repos->size())
                {
                    return;
                }

                const auto choice = (*profiles)[static_cast<size_t>(pIdx)];
                const auto repo = (*repos)[static_cast<size_t>(rIdx)];
                const bool isYolo = yoloCheck.IsChecked() && yoloCheck.IsChecked().Value();
                const bool wantWorktree = autoWorktreeCheck.IsChecked() && autoWorktreeCheck.IsChecked().Value();
                const auto issueNorm = Tab::NormalizeIssueLabel(issueBox.Text());
                const std::wstring instrText{ instrBox.Text() };
                const int32_t gIdx = groupCombo.SelectedIndex();
                std::wstring groupText;
                if (gIdx == newSwarmIdx)
                {
                    groupText = AgentSessionEnumerator::detail::TrimW(std::wstring{ groupBox.Text() });
                }
                else if (gIdx >= 1 && static_cast<size_t>(gIdx - 1) < existingSwarms->size())
                {
                    groupText = (*existingSwarms)[static_cast<size_t>(gIdx - 1)];
                }
                if (groupText.empty() && !issueNorm.empty())
                {
                    std::wstring digits;
                    for (const wchar_t ch : issueNorm)
                    {
                        if (ch >= L'0' && ch <= L'9') digits.push_back(ch);
                        else if (!digits.empty()) break;
                    }
                    if (!digits.empty())
                    {
                        const int num = _wtoi(digits.c_str());
                        if (num > 0)
                        {
                            groupText = p->_FindSwarmLabelForIssue(num);
                        }
                    }
                }

                std::wstring tabTitle{ titleBox.Text() };
                if (tabTitle.empty())
                {
                    tabTitle = repo.name;
                    if (!issueNorm.empty())
                    {
                        tabTitle += L" " + std::wstring{ issueNorm };
                    }
                }

                auto finishLaunch = [weakThis, choice, repo, isYolo, issueNorm, instrText, groupText, tabTitle](const std::wstring& targetDir) {
                    auto p2 = weakThis.get();
                    if (!p2) return;

                    NewTerminalArgs args;
                    args.Profile(::Microsoft::Console::Utils::GuidToString(choice.profile.Guid()));
                    args.StartingDirectory(winrt::hstring{ targetDir });
                    args.TabTitle(winrt::hstring{ tabTitle });
                    std::wstring preassignedSessionId;
                    if (!choice.agentShort.empty())
                    {
                        const auto launchCmd = AgentSessionEnumerator::BuildNewAgentCommand(
                            choice.agentShort, isYolo, instrText, &preassignedSessionId);
                        if (!launchCmd.empty())
                        {
                            args.Commandline(winrt::hstring{ launchCmd });
                        }
                    }

                    auto pane = p2->_MakePane(args);
                    if (!pane)
                    {
                        return;
                    }
                    auto tab = p2->_CreateNewTabFromPane(pane);
                    if (auto tabImpl = _GetTabImpl(tab))
                    {
                        tabImpl->SetManagedAgent(true);
                        tabImpl->SetTabText(winrt::hstring{ tabTitle });
                        tabImpl->SetTabMetadata(issueNorm,
                                                winrt::hstring{ targetDir },
                                                winrt::hstring{ choice.agentShort },
                                                winrt::hstring{ groupText });
                        tabImpl->SetBoundAgentSession(choice.agentShort, preassignedSessionId, isYolo);
                        const auto gitInfo = AgentSessionEnumerator::ReadGitCheckoutInfo(targetDir);
                        if (!gitInfo.repoSlug.empty() || !gitInfo.branch.empty() || gitInfo.isWorktree)
                        {
                            tabImpl->UpdateLiveTelemetry({}, gitInfo.branch, gitInfo.isWorktree, gitInfo.worktreeName, targetDir, gitInfo.repoSlug);
                        }
                        p2->_SaveManagedAgentsManifest();
                    }
                };

                if (wantWorktree)
                {
                    auto dispatcher = p->Dispatcher();
                    std::thread([dispatcher, repoFull = repo.fullPath, agent = choice.agentShort, issueStr = std::wstring{ issueNorm }, finishLaunch]() {
                        std::wstring wtPath;
                        std::wstring err;
                        const bool ok = AgentSessionEnumerator::CreateOrReuseGitWorktree(repoFull, agent, issueStr, wtPath, err);
                        dispatcher.RunAsync(CoreDispatcherPriority::Normal, [ok, wtPath, repoFull, finishLaunch]() {
                            finishLaunch(ok && !wtPath.empty() ? wtPath : repoFull);
                        });
                    }).detach();
                }
                else
                {
                    finishLaunch(repo.fullPath);
                }
            };

            WUX::Controls::Button primaryBtn{ nullptr };
            const WUX::Controls::Control initialFocusControl = (prefill && !prefill->issueNumber.empty())
                                                                   ? profileCombo.as<WUX::Controls::Control>()
                                                                   : issueBox.as<WUX::Controls::Control>();
            self->_ShowModalOverlay(L"Launch New Agent",
                                    panel,
                                    L"Launch",
                                    onLaunch,
                                    L"",
                                    nullptr,
                                    L"Cancel",
                                    initialFocusControl,
                                    &primaryBtn);
            if (primaryBtn)
            {
                primaryBtn.IsEnabled(!profiles->empty() && !repos->empty());
            }
        });
    }

    void TerminalPage::_OnCopilotSessionPickerClick(const IInspectable& /*sender*/, const WUX::RoutedEventArgs& /*eventArgs*/)
    {
        _ShowAgentSessionPicker();
    }

    void TerminalPage::_OnUpdateRestartClick(const IInspectable& /*sender*/, const WUX::RoutedEventArgs& /*eventArgs*/)
    {
        namespace fs = std::filesystem;
        fs::path scriptPath;

        // Walk up from the running exe directory to locate tools\redeploy-dev.ps1
        wchar_t exeBuf[MAX_PATH] = {};
        if (GetModuleFileNameW(nullptr, exeBuf, ARRAYSIZE(exeBuf)) > 0)
        {
            std::error_code ec;
            fs::path dir = fs::path(exeBuf).parent_path();
            for (int depth = 0; depth < 8 && !dir.empty(); ++depth)
            {
                const auto candidate = dir / L"tools" / L"redeploy-dev.ps1";
                if (fs::exists(candidate, ec))
                {
                    scriptPath = candidate;
                    break;
                }
                const auto parent = dir.parent_path();
                if (parent == dir)
                {
                    break;
                }
                dir = parent;
            }
        }
        if (scriptPath.empty())
        {
            scriptPath = L"C:\\source\\tabbedterminal\\tools\\redeploy-dev.ps1";
        }

        std::wstring script =
            L"powershell.exe -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden "
            L"-File \"" + scriptPath.wstring() + L"\"";

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        CreateProcessW(nullptr, script.data(), nullptr, nullptr, FALSE,
            CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW | DETACHED_PROCESS,
            nullptr, nullptr, &si, &pi);
        if (pi.hProcess) CloseHandle(pi.hProcess);
        if (pi.hThread) CloseHandle(pi.hThread);

        // Close this window so the detached script can copy binaries, re-register, and relaunch.
        CloseWindowRequested.raise(*this, nullptr);
    }

    void TerminalPage::_OnWebBrowserButtonClick(const IInspectable& /*sender*/, const WUX::RoutedEventArgs& /*eventArgs*/)
    {
        auto weakThis = get_weak();

        // Use dispatcher to show dialog asynchronously
        Dispatcher().RunAsync(winrt::Windows::UI::Core::CoreDispatcherPriority::Normal, [weakThis]() {
            auto page = weakThis.get();
            if (!page)
                return;

            auto panel = WUX::Controls::StackPanel();
            panel.Spacing(8);
            panel.MinWidth(380);

            auto urlLabel = WUX::Controls::TextBlock();
            urlLabel.Text(L"Enter URL:");
            panel.Children().Append(urlLabel);

            auto urlInput = WUX::Controls::TextBox();
            urlInput.PlaceholderText(L"https://example.com");
            urlInput.Text(L"http://");
            panel.Children().Append(urlInput);

            auto existingSwarms = std::make_shared<std::vector<std::wstring>>();
            {
                std::unordered_set<std::wstring> seenSwarmLow;
                auto addSwarm = [&existingSwarms, &seenSwarmLow](const std::wstring& raw) {
                    const std::wstring trimmed = AgentSessionEnumerator::detail::TrimW(raw);
                    if (!trimmed.empty() && toLowerSidebar(trimmed) != L"ungrouped" && seenSwarmLow.insert(toLowerSidebar(trimmed)).second)
                    {
                        existingSwarms->push_back(trimmed);
                    }
                };
                for (uint32_t i = 0; i < page->_tabs.Size(); ++i)
                {
                    if (auto tabImpl = _GetTabImpl(page->_tabs.GetAt(i)))
                    {
                        addSwarm(std::wstring{ tabImpl->GetGroupName() });
                    }
                }
                for (const auto& rec : page->_pendingManagedRestores)
                {
                    addSwarm(rec.swarmGroup);
                }
                for (const auto& sw : page->_customSwarms)
                {
                    addSwarm(sw);
                }
                std::sort(existingSwarms->begin(), existingSwarms->end(), [](const std::wstring& a, const std::wstring& b) {
                    return toLowerSidebar(a) < toLowerSidebar(b);
                });
            }
            const int32_t newSwarmIdx = gsl::narrow_cast<int32_t>(existingSwarms->size()) + 1;

            auto groupLabel = WUX::Controls::TextBlock();
            groupLabel.Text(L"Group / Swarm (optional):");
            panel.Children().Append(groupLabel);

            auto groupCombo = WUX::Controls::ComboBox();
            groupCombo.HorizontalAlignment(WUX::HorizontalAlignment::Stretch);
            groupCombo.Items().Append(winrt::box_value(L"(None)"));
            for (const auto& sw : *existingSwarms)
            {
                groupCombo.Items().Append(winrt::box_value(winrt::hstring{ sw }));
            }
            groupCombo.Items().Append(winrt::box_value(L"+ New swarm..."));
            groupCombo.SelectedIndex(0);
            panel.Children().Append(groupCombo);

            auto groupBox = WUX::Controls::TextBox();
            groupBox.PlaceholderText(L"e.g. Swarm A, Release 1.0");
            groupBox.Visibility(WUX::Visibility::Collapsed);
            panel.Children().Append(groupBox);

            groupCombo.SelectionChanged([groupCombo, groupBox, newSwarmIdx](auto&&, auto&&) {
                if (groupCombo.SelectedIndex() == newSwarmIdx)
                {
                    groupBox.Visibility(WUX::Visibility::Visible);
                    groupBox.Focus(WUX::FocusState::Programmatic);
                }
                else
                {
                    groupBox.Visibility(WUX::Visibility::Collapsed);
                }
            });

            auto openUrl = [weakThis, urlInput, existingSwarms, groupCombo, groupBox, newSwarmIdx]() {
                if (auto p = weakThis.get())
                {
                    auto url = urlInput.Text();
                    if (!url.empty())
                    {
                        std::wstring urlStr(url);
                        if (urlStr.find(L"://") == std::wstring::npos)
                            urlStr = L"http://" + urlStr;

                        const int32_t gIdx = groupCombo.SelectedIndex();
                        std::wstring groupText;
                        if (gIdx == newSwarmIdx)
                        {
                            groupText = AgentSessionEnumerator::detail::TrimW(std::wstring{ groupBox.Text() });
                        }
                        else if (gIdx >= 1 && static_cast<size_t>(gIdx - 1) < existingSwarms->size())
                        {
                            groupText = (*existingSwarms)[static_cast<size_t>(gIdx - 1)];
                        }

                        winrt::hstring finalUrl(urlStr);
                        winrt::TerminalApp::Tab tab{ nullptr };
                        try
                        {
                            Windows::Foundation::Uri uri(finalUrl);
                            tab = p->_CreateWebViewTab(finalUrl, uri.Host());
                        }
                        catch (...)
                        {
                            tab = p->_CreateWebViewTab(finalUrl, L"Web");
                        }
                        if (tab)
                        {
                            if (auto tabImpl = _GetTabImpl(tab))
                            {
                                tabImpl->SetTabMetadata(L"", L"", L"Web", winrt::hstring{ groupText });
                            }
                            if (!groupText.empty())
                            {
                                p->_collapsedSidebarGroups.erase(groupText);
                                p->_RebuildVerticalTabSidebar();
                            }
                        }
                    }
                }
            };

            urlInput.KeyDown([weakThis, openUrl](auto&&, const WUX::Input::KeyRoutedEventArgs& e) {
                if (e.Key() == Windows::System::VirtualKey::Enter)
                {
                    openUrl();
                    if (auto p = weakThis.get())
                    {
                        p->_CloseModalOverlay();
                    }
                    e.Handled(true);
                }
            });

            page->_ShowModalOverlay(L"Open Web Tab",
                                    panel,
                                    L"Open",
                                    openUrl,
                                    L"",
                                    nullptr,
                                    L"Cancel",
                                    urlInput);
        });
    }

    void TerminalPage::_OnChatGptButtonClick(const IInspectable& /*sender*/, const WUX::RoutedEventArgs& /*eventArgs*/)
    {
        _ShowChatGptPromptOverlay();
    }

    namespace
    {
        std::wstring trimWhitespaceSv(std::wstring_view s)
        {
            size_t start = 0;
            while (start < s.size() && (s[start] == L' ' || s[start] == L'\t' || s[start] == L'\r' || s[start] == L'\n'))
            {
                ++start;
            }
            size_t end = s.size();
            while (end > start && (s[end - 1] == L' ' || s[end - 1] == L'\t' || s[end - 1] == L'\r' || s[end - 1] == L'\n'))
            {
                --end;
            }
            return std::wstring{ s.substr(start, end - start) };
        }

        std::wstring urlEncodeUtf8(std::wstring_view text)
        {
            if (text.empty())
            {
                return {};
            }
            const int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
            if (needed <= 0)
            {
                return {};
            }
            std::string utf8(static_cast<size_t>(needed), '\0');
            WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), utf8.data(), needed, nullptr, nullptr);

            static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
            std::wstring out;
            out.reserve(utf8.size() * 2);
            for (const char ch : utf8)
            {
                const unsigned char b = static_cast<unsigned char>(ch);
                const bool isUnreserved =
                    (b >= 'A' && b <= 'Z') ||
                    (b >= 'a' && b <= 'z') ||
                    (b >= '0' && b <= '9') ||
                    b == '-' || b == '_' || b == '.' || b == '~';
                if (isUnreserved)
                {
                    out.push_back(static_cast<wchar_t>(b));
                }
                else
                {
                    out.push_back(L'%');
                    out.push_back(kHex[(b >> 4) & 0xFu]);
                    out.push_back(kHex[b & 0xFu]);
                }
            }
            return out;
        }

        std::wstring formatOpenIssuesChatPrompt(const std::wstring& repo, const std::vector<GitHubCliHelper::GhItem>& issues)
        {
            std::wstring prompt = L"Here are the open GitHub issues in " + repo + L" (" +
                                  std::to_wstring(issues.size()) + L" total):\n";
            constexpr size_t kMaxPromptChars = 3200;
            size_t included = 0;
            for (const auto& iss : issues)
            {
                std::wstring line = L"- #" + std::to_wstring(iss.number) + L": " + iss.title;
                if (!iss.labels.empty())
                {
                    line += L" [";
                    for (size_t i = 0; i < iss.labels.size() && i < 3; ++i)
                    {
                        if (i > 0) line += L", ";
                        line += iss.labels[i].name;
                    }
                    line += L"]";
                }
                line += L"\n";
                if (prompt.size() + line.size() > kMaxPromptChars && included > 0)
                {
                    prompt += L"... and " + std::to_wstring(issues.size() - included) + L" more open issues.\n";
                    break;
                }
                prompt += line;
                ++included;
            }
            prompt += L"\nLet's prioritize, group, and plan how to tackle these open issues.";
            return prompt;
        }

        std::wstring formatUnmergedPrsChatPrompt(const std::wstring& repo, const std::vector<GitHubCliHelper::GhItem>& prs)
        {
            std::wstring prompt = L"Here are the unmerged (open) GitHub pull requests in " + repo + L" (" +
                                  std::to_wstring(prs.size()) + L" total):\n";
            constexpr size_t kMaxPromptChars = 3200;
            size_t included = 0;
            for (const auto& pr : prs)
            {
                std::wstring line = L"- PR #" + std::to_wstring(pr.number);
                if (pr.isDraft) line += L" [DRAFT]";
                if (!pr.headRefName.empty()) line += L" (" + pr.headRefName + L")";
                line += L": " + pr.title + L"\n";
                if (prompt.size() + line.size() > kMaxPromptChars && included > 0)
                {
                    prompt += L"... and " + std::to_wstring(prs.size() - included) + L" more unmerged PRs.\n";
                    break;
                }
                prompt += line;
                ++included;
            }
            prompt += L"\nLet's review merge order, conflicts, and what needs attention first.";
            return prompt;
        }
    }

    void TerminalPage::_OpenExternalBrowser(const std::wstring& url) const
    {
        if (url.empty())
        {
            return;
        }
        const auto low = toLowerSidebar(url);
        if (low.rfind(L"https://", 0) != 0 && low.rfind(L"http://", 0) != 0)
        {
            return;
        }
        ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    namespace
    {
        struct AiChatProvider
        {
            const wchar_t* name;
            const wchar_t* label;
            const wchar_t* baseUrl;
            const wchar_t* queryPrefix;
            bool copyToClipboard;
            Windows::UI::Color tabColor;
        };

        const AiChatProvider kAiChatProviders[] = {
            { L"ChatGPT", L"ChatGPT (chatgpt.com/?q=)", L"https://chatgpt.com/", L"https://chatgpt.com/?q=", false, { 255, 16, 163, 127 } },
            { L"Claude", L"Claude (claude.ai/new?q=)", L"https://claude.ai/new", L"https://claude.ai/new?q=", false, { 255, 217, 119, 87 } },
            { L"Gemini", L"Gemini (copies prompt -> Ctrl+V)", L"https://gemini.google.com/app", nullptr, true, { 255, 66, 133, 244 } },
            { L"Grok", L"Grok (grok.com/?q=)", L"https://grok.com/", L"https://grok.com/?q=", false, { 255, 148, 163, 184 } },
            { L"Perplexity", L"Perplexity (perplexity.ai/?q=)", L"https://www.perplexity.ai/", L"https://www.perplexity.ai/search?q=", false, { 255, 32, 184, 205 } },
            { L"Copilot", L"Copilot (copilot.microsoft.com/?q=)", L"https://copilot.microsoft.com/", L"https://copilot.microsoft.com/?q=", false, { 255, 99, 102, 241 } },
        };

        void copyTextToClipboard(const std::wstring& text)
        {
            if (text.empty()) return;
            if (!OpenClipboard(nullptr)) return;
            EmptyClipboard();
            const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
            HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
            if (hMem)
            {
                if (void* ptr = GlobalLock(hMem))
                {
                    std::memcpy(ptr, text.c_str(), bytes);
                    GlobalUnlock(hMem);
                    SetClipboardData(CF_UNICODETEXT, hMem);
                }
                else
                {
                    GlobalFree(hMem);
                }
            }
            CloseClipboard();
        }
    }

    std::wstring TerminalPage::_BuildAiChatUrl(size_t providerIdx, std::wstring_view prompt) const
    {
        if (providerIdx >= std::size(kAiChatProviders))
        {
            providerIdx = 0;
        }
        const auto& prov = kAiChatProviders[providerIdx];
        const std::wstring trimmed = trimWhitespaceSv(prompt);
        if (trimmed.empty() || !prov.queryPrefix)
        {
            return prov.baseUrl;
        }
        return std::wstring{ prov.queryPrefix } + urlEncodeUtf8(trimmed);
    }

    std::wstring TerminalPage::_BuildChatGptUrl(std::wstring_view prompt) const
    {
        return _BuildAiChatUrl(_selectedAiChatProvider, prompt);
    }

    namespace
    {
        std::filesystem::path getChatGptTemplatesConfigPath()
        {
            try
            {
                const auto localFolder = Windows::Storage::ApplicationData::Current().LocalFolder().Path();
                return std::filesystem::path{ std::wstring_view{ localFolder } } / L"chatgpt-templates.cfg";
            }
            catch (...)
            {
                wchar_t* localAppData = nullptr;
                size_t len = 0;
                if (_wdupenv_s(&localAppData, &len, L"LOCALAPPDATA") == 0 && localAppData)
                {
                    std::filesystem::path p = std::filesystem::path(localAppData) / L"TabbedTerminal" / L"chatgpt-templates.cfg";
                    std::free(localAppData);
                    return p;
                }
                return {};
            }
        }

        std::wstring escapeTemplateValue(std::wstring_view s)
        {
            std::wstring out;
            out.reserve(s.size() + 8);
            for (const wchar_t ch : s)
            {
                if (ch == L'\\') out += L"\\\\";
                else if (ch == L'\n') out += L"\\n";
                else if (ch == L'\r') continue;
                else out.push_back(ch);
            }
            return out;
        }

        std::wstring unescapeTemplateValue(std::wstring_view s)
        {
            std::wstring out;
            out.reserve(s.size());
            for (size_t i = 0; i < s.size(); ++i)
            {
                if (s[i] == L'\\' && i + 1 < s.size())
                {
                    const wchar_t next = s[i + 1];
                    if (next == L'n') { out.push_back(L'\n'); ++i; continue; }
                    if (next == L'\\') { out.push_back(L'\\'); ++i; continue; }
                }
                out.push_back(s[i]);
            }
            return out;
        }

        std::wstring applyTemplateToken(std::wstring tmpl, std::wstring_view key, std::wstring_view val)
        {
            size_t pos = 0;
            while ((pos = tmpl.find(key, pos)) != std::wstring::npos)
            {
                tmpl.replace(pos, key.size(), val);
                pos += val.size();
            }
            return tmpl;
        }
    }

    void TerminalPage::_EnsureChatGptTemplatesLoaded()
    {
        if (_chatGptTemplatesLoaded)
        {
            return;
        }
        _chatGptTemplatesLoaded = true;
        _chatGptTemplates.issueTemplate =
            L"Let's discuss GitHub issue #{number} in {repo}: \"{title}\"\nLabels: {labels}\nURL: {url}\n\nHelp me analyze the requirements, edge cases, and implementation plan.";
        _chatGptTemplates.prTemplate =
            L"Let's review and discuss GitHub PR #{number} in {repo}: \"{title}\"\nBranch: {branch}{draft}\nLabels: {labels}\nURL: {url}\n\nHelp me review the design, risks, and merge readiness.";
        _chatGptTemplates.openIssuesTemplate =
            L"Here are the open GitHub issues in {repo} ({count} total):\n{list}\nLet's prioritize, group, and plan how to tackle these open issues.";
        _chatGptTemplates.unmergedPrsTemplate =
            L"Here are the unmerged (open) GitHub pull requests in {repo} ({count} total):\n{list}\nLet's review merge order, conflicts, and what needs attention first.";

        try
        {
            const auto path = getChatGptTemplatesConfigPath();
            if (path.empty() || !std::filesystem::exists(path))
            {
                return;
            }
            std::wifstream in(path);
            if (!in.is_open())
            {
                return;
            }
            std::wstring line;
            while (std::getline(in, line))
            {
                if (!line.empty() && line.back() == L'\r') line.pop_back();
                const auto eq = line.find(L'=');
                if (eq == std::wstring::npos) continue;
                const auto k = line.substr(0, eq);
                const auto v = unescapeTemplateValue(line.substr(eq + 1));
                if (k == L"issue" && !v.empty()) _chatGptTemplates.issueTemplate = v;
                else if (k == L"pr" && !v.empty()) _chatGptTemplates.prTemplate = v;
                else if (k == L"openIssues" && !v.empty()) _chatGptTemplates.openIssuesTemplate = v;
                else if (k == L"unmergedPrs" && !v.empty()) _chatGptTemplates.unmergedPrsTemplate = v;
            }
        }
        catch (...) {}
    }

    void TerminalPage::_SaveChatGptTemplates() const
    {
        try
        {
            const auto path = getChatGptTemplatesConfigPath();
            if (path.empty()) return;
            std::error_code ec;
            std::filesystem::create_directories(path.parent_path(), ec);
            std::wofstream out(path, std::ios::trunc);
            if (!out.is_open()) return;
            out << L"issue=" << escapeTemplateValue(_chatGptTemplates.issueTemplate) << L"\n";
            out << L"pr=" << escapeTemplateValue(_chatGptTemplates.prTemplate) << L"\n";
            out << L"openIssues=" << escapeTemplateValue(_chatGptTemplates.openIssuesTemplate) << L"\n";
            out << L"unmergedPrs=" << escapeTemplateValue(_chatGptTemplates.unmergedPrsTemplate) << L"\n";
        }
        catch (...) {}
    }

    void TerminalPage::_ShowChatGptTemplatesOverlay()
    {
        _EnsureChatGptTemplatesLoaded();
        auto weakThis = get_weak();

        Dispatcher().RunAsync(CoreDispatcherPriority::Normal, [weakThis]() {
            auto page = weakThis.get();
            if (!page) return;

            auto panel = WUX::Controls::StackPanel();
            panel.Spacing(8);
            panel.MinWidth(560);

            auto hint = WUX::Controls::TextBlock();
            hint.Text(L"Placeholders: {repo}, {number}, {title}, {branch}, {draft}, {labels}, {url}, {count}, {list}");
            hint.FontSize(11);
            hint.Opacity(0.75);
            hint.TextWrapping(WUX::TextWrapping::Wrap);
            panel.Children().Append(hint);

            auto addBox = [&panel](const wchar_t* label, const std::wstring& value) {
                auto lbl = WUX::Controls::TextBlock();
                lbl.Text(label);
                lbl.FontSize(11.5);
                lbl.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
                panel.Children().Append(lbl);

                auto tb = WUX::Controls::TextBox();
                tb.AcceptsReturn(true);
                tb.TextWrapping(WUX::TextWrapping::Wrap);
                tb.MinHeight(68);
                tb.MaxHeight(120);
                tb.Text(winrt::hstring{ value });
                panel.Children().Append(tb);
                return tb;
            };

            auto issueTb = addBox(L"Single Issue Template:", page->_chatGptTemplates.issueTemplate);
            auto prTb = addBox(L"Single PR Template:", page->_chatGptTemplates.prTemplate);
            auto openIssuesTb = addBox(L"All Open Issues Template:", page->_chatGptTemplates.openIssuesTemplate);
            auto unmergedPrsTb = addBox(L"Unmerged PRs Template:", page->_chatGptTemplates.unmergedPrsTemplate);

            auto onSave = [weakThis, issueTb, prTb, openIssuesTb, unmergedPrsTb]() {
                if (auto p = weakThis.get())
                {
                    if (!issueTb.Text().empty()) p->_chatGptTemplates.issueTemplate = std::wstring{ issueTb.Text() };
                    if (!prTb.Text().empty()) p->_chatGptTemplates.prTemplate = std::wstring{ prTb.Text() };
                    if (!openIssuesTb.Text().empty()) p->_chatGptTemplates.openIssuesTemplate = std::wstring{ openIssuesTb.Text() };
                    if (!unmergedPrsTb.Text().empty()) p->_chatGptTemplates.unmergedPrsTemplate = std::wstring{ unmergedPrsTb.Text() };
                    p->_SaveChatGptTemplates();
                }
            };

            auto onReset = [weakThis]() {
                if (auto p = weakThis.get())
                {
                    p->_chatGptTemplatesLoaded = false;
                    p->_EnsureChatGptTemplatesLoaded();
                    p->_SaveChatGptTemplates();
                }
            };

            page->_ShowModalOverlay(L"Configure ChatGPT Prompt Templates",
                                    panel,
                                    L"Save",
                                    onSave,
                                    L"Reset Defaults",
                                    onReset,
                                    L"Cancel",
                                    issueTb);
        });
    }

    void TerminalPage::_OpenAiChatTab(size_t providerIdx,
                                      std::wstring_view prompt,
                                      std::wstring_view titleOverride,
                                      std::wstring_view issueOverride,
                                      std::wstring_view groupOverride)
    {
        if (providerIdx >= std::size(kAiChatProviders))
        {
            providerIdx = 0;
        }
        const auto& prov = kAiChatProviders[providerIdx];
        const std::wstring trimmed = trimWhitespaceSv(prompt);
        if (!trimmed.empty() && prov.copyToClipboard)
        {
            copyTextToClipboard(trimmed);
        }
        const std::wstring url = _BuildAiChatUrl(providerIdx, trimmed);

        std::wstring tabTitle;
        if (!titleOverride.empty())
        {
            tabTitle = std::wstring{ titleOverride };
            const std::wstring defaultPrefix = L"ChatGPT: ";
            if (providerIdx != 0 && tabTitle.rfind(defaultPrefix, 0) == 0)
            {
                tabTitle = std::wstring{ prov.name } + L": " + tabTitle.substr(defaultPrefix.size());
            }
        }
        else if (!trimmed.empty())
        {
            std::wstring firstLine = trimmed;
            const auto nl = firstLine.find_first_of(L"\r\n");
            if (nl != std::wstring::npos)
            {
                firstLine = firstLine.substr(0, nl);
            }
            if (firstLine.size() > 28)
            {
                firstLine = firstLine.substr(0, 28) + L"...";
            }
            tabTitle = std::wstring{ prov.name } + L": " + firstLine;
        }
        else
        {
            tabTitle = prov.name;
        }

        auto tab = _CreateWebViewTab(winrt::hstring{ url }, winrt::hstring{ tabTitle });
        if (tab)
        {
            if (auto tabImpl = _GetTabImpl(tab))
            {
                tabImpl->SetTabText(winrt::hstring{ tabTitle });
                tabImpl->SetTabMetadata(winrt::hstring{ issueOverride }, L"", L"Web", winrt::hstring{ groupOverride });
                tabImpl->SetRuntimeTabColor(prov.tabColor);
            }
        }
    }

    void TerminalPage::_OpenChatGptTab(std::wstring_view prompt, std::wstring_view titleOverride)
    {
        _OpenAiChatTab(_selectedAiChatProvider, prompt, titleOverride);
    }

    void TerminalPage::_ShowChatGptPromptOverlay(std::wstring_view initialPrompt,
                                                 std::wstring_view titleHint,
                                                 std::wstring_view groupHint,
                                                 std::wstring_view issueHint)
    {
        auto weakThis = get_weak();
        const std::wstring promptCopy{ initialPrompt };
        const std::wstring titleHintCopy{ titleHint };
        const std::wstring groupHintCopy{ groupHint };
        const std::wstring issueHintCopy{ issueHint };

        Dispatcher().RunAsync(CoreDispatcherPriority::Normal, [weakThis, promptCopy, titleHintCopy, groupHintCopy, issueHintCopy]() {
            auto page = weakThis.get();
            if (!page)
            {
                return;
            }

            auto panel = WUX::Controls::StackPanel();
            panel.Spacing(8);
            panel.MinWidth(520);

            auto topBar = WUX::Controls::StackPanel();
            topBar.Orientation(WUX::Controls::Orientation::Horizontal);
            topBar.Spacing(6);

            auto providerCombo = WUX::Controls::ComboBox();
            providerCombo.MinWidth(215);
            providerCombo.FontSize(11);
            for (const auto& prov : kAiChatProviders)
            {
                providerCombo.Items().Append(winrt::box_value(prov.label));
            }
            if (page->_selectedAiChatProvider >= std::size(kAiChatProviders))
            {
                page->_selectedAiChatProvider = 0;
            }
            providerCombo.SelectedIndex(gsl::narrow_cast<int32_t>(page->_selectedAiChatProvider));
            topBar.Children().Append(providerCombo);

            auto tmplBtn = WUX::Controls::Button();
            tmplBtn.Content(winrt::box_value(L"Templates..."));
            tmplBtn.Padding(WUX::ThicknessHelper::FromLengths(8, 3, 8, 3));
            tmplBtn.FontSize(11);
            tmplBtn.Click([weakThis](auto&&, auto&&) {
                if (auto p = weakThis.get())
                {
                    p->Dispatcher().RunAsync(CoreDispatcherPriority::Normal, [weakThis]() {
                        if (auto p2 = weakThis.get()) p2->_ShowChatGptTemplatesOverlay();
                    });
                }
            });
            topBar.Children().Append(tmplBtn);

            auto blankExtBtn = WUX::Controls::Button();
            blankExtBtn.Content(winrt::box_value(L"Open Blank (Browser)"));
            blankExtBtn.Padding(WUX::ThicknessHelper::FromLengths(8, 3, 8, 3));
            blankExtBtn.FontSize(11);
            blankExtBtn.Click([weakThis, providerCombo](auto&&, auto&&) {
                if (auto p = weakThis.get())
                {
                    const int32_t idx = providerCombo.SelectedIndex();
                    const size_t safeIdx = (idx >= 0 && static_cast<size_t>(idx) < std::size(kAiChatProviders)) ? static_cast<size_t>(idx) : 0;
                    p->_OpenExternalBrowser(kAiChatProviders[safeIdx].baseUrl);
                    p->_CloseModalOverlay();
                }
            });
            topBar.Children().Append(blankExtBtn);
            panel.Children().Append(topBar);

            auto label = WUX::Controls::TextBlock();
            label.TextWrapping(WUX::TextWrapping::Wrap);
            panel.Children().Append(label);

            auto promptBox = WUX::Controls::TextBox();
            promptBox.AcceptsReturn(true);
            promptBox.TextWrapping(WUX::TextWrapping::Wrap);
            promptBox.MinHeight(120);
            promptBox.MaxHeight(280);
            promptBox.PlaceholderText(L"Ask anything... (Ctrl+Enter to open in tab)");
            promptBox.Text(winrt::hstring{ promptCopy });
            panel.Children().Append(promptBox);

            auto existingSwarms = std::make_shared<std::vector<std::wstring>>();
            {
                std::unordered_set<std::wstring> seenSwarmLow;
                auto addSwarm = [&existingSwarms, &seenSwarmLow](const std::wstring& raw) {
                    const std::wstring trimmed = AgentSessionEnumerator::detail::TrimW(raw);
                    if (!trimmed.empty() && toLowerSidebar(trimmed) != L"ungrouped" && seenSwarmLow.insert(toLowerSidebar(trimmed)).second)
                    {
                        existingSwarms->push_back(trimmed);
                    }
                };
                for (uint32_t i = 0; i < page->_tabs.Size(); ++i)
                {
                    if (auto tabImpl = _GetTabImpl(page->_tabs.GetAt(i)))
                    {
                        addSwarm(std::wstring{ tabImpl->GetGroupName() });
                    }
                }
                for (const auto& rec : page->_pendingManagedRestores)
                {
                    addSwarm(rec.swarmGroup);
                }
                for (const auto& sw : page->_customSwarms)
                {
                    addSwarm(sw);
                }
                std::sort(existingSwarms->begin(), existingSwarms->end(), [](const std::wstring& a, const std::wstring& b) {
                    return toLowerSidebar(a) < toLowerSidebar(b);
                });
            }
            const int32_t newSwarmIdx = gsl::narrow_cast<int32_t>(existingSwarms->size()) + 1;

            auto groupLabel = WUX::Controls::TextBlock();
            groupLabel.Text(L"Group / Swarm (optional):");
            panel.Children().Append(groupLabel);

            auto groupCombo = WUX::Controls::ComboBox();
            groupCombo.HorizontalAlignment(WUX::HorizontalAlignment::Stretch);
            groupCombo.Items().Append(winrt::box_value(L"(None)"));
            for (const auto& sw : *existingSwarms)
            {
                groupCombo.Items().Append(winrt::box_value(winrt::hstring{ sw }));
            }
            groupCombo.Items().Append(winrt::box_value(L"+ New swarm..."));
            groupCombo.SelectedIndex(0);
            panel.Children().Append(groupCombo);

            auto groupBox = WUX::Controls::TextBox();
            groupBox.PlaceholderText(L"e.g. Swarm A, Release 1.0");
            groupBox.Visibility(WUX::Visibility::Collapsed);
            panel.Children().Append(groupBox);

            if (!groupHintCopy.empty())
            {
                const std::wstring trimmedHint = AgentSessionEnumerator::detail::TrimW(groupHintCopy);
                const auto lowHint = toLowerSidebar(trimmedHint);
                int32_t matchIdx = -1;
                for (size_t i = 0; i < existingSwarms->size(); ++i)
                {
                    if (toLowerSidebar((*existingSwarms)[i]) == lowHint)
                    {
                        matchIdx = gsl::narrow_cast<int32_t>(i) + 1;
                        break;
                    }
                }
                if (matchIdx >= 1)
                {
                    groupCombo.SelectedIndex(matchIdx);
                }
                else if (!trimmedHint.empty() && lowHint != L"ungrouped")
                {
                    groupCombo.SelectedIndex(newSwarmIdx);
                    groupBox.Text(winrt::hstring{ trimmedHint });
                    groupBox.Visibility(WUX::Visibility::Visible);
                }
            }

            groupCombo.SelectionChanged([groupCombo, groupBox, newSwarmIdx](auto&&, auto&&) {
                if (groupCombo.SelectedIndex() == newSwarmIdx)
                {
                    groupBox.Visibility(WUX::Visibility::Visible);
                    groupBox.Focus(WUX::FocusState::Programmatic);
                }
                else
                {
                    groupBox.Visibility(WUX::Visibility::Collapsed);
                }
            });

            auto syncProviderHint = [weakThis, providerCombo, label]() {
                const int32_t idx = providerCombo.SelectedIndex();
                const size_t safeIdx = (idx >= 0 && static_cast<size_t>(idx) < std::size(kAiChatProviders)) ? static_cast<size_t>(idx) : 0;
                if (auto p = weakThis.get())
                {
                    p->_selectedAiChatProvider = safeIdx;
                }
                const auto& prov = kAiChatProviders[safeIdx];
                if (prov.queryPrefix)
                {
                    label.Text(winrt::hstring{ std::wstring{ L"Prompt (uses " } + prov.queryPrefix + L"...):" });
                }
                else
                {
                    label.Text(winrt::hstring{ std::wstring{ L"Prompt (no ?q= URL param on " } + prov.name + L" — auto-copies to clipboard, press Ctrl+V):" });
                }
            };
            syncProviderHint();
            providerCombo.SelectionChanged([syncProviderHint](auto&&, auto&&) {
                syncProviderHint();
            });

            auto sendPrompt = [weakThis, providerCombo, promptBox, titleHintCopy, issueHintCopy, existingSwarms, groupCombo, groupBox, newSwarmIdx]() {
                if (auto p = weakThis.get())
                {
                    const int32_t idx = providerCombo.SelectedIndex();
                    const size_t safeIdx = (idx >= 0 && static_cast<size_t>(idx) < std::size(kAiChatProviders)) ? static_cast<size_t>(idx) : 0;
                    p->_selectedAiChatProvider = safeIdx;
                    const int32_t gIdx = groupCombo.SelectedIndex();
                    std::wstring groupText;
                    if (gIdx == newSwarmIdx)
                    {
                        groupText = AgentSessionEnumerator::detail::TrimW(std::wstring{ groupBox.Text() });
                    }
                    else if (gIdx >= 1 && static_cast<size_t>(gIdx - 1) < existingSwarms->size())
                    {
                        groupText = (*existingSwarms)[static_cast<size_t>(gIdx - 1)];
                    }
                    p->_OpenAiChatTab(safeIdx, promptBox.Text(), titleHintCopy, issueHintCopy, groupText);
                    if (!groupText.empty())
                    {
                        p->_collapsedSidebarGroups.erase(groupText);
                        p->_RebuildVerticalTabSidebar();
                    }
                }
            };

            auto sendBrowser = [weakThis, providerCombo, promptBox]() {
                if (auto p = weakThis.get())
                {
                    const int32_t idx = providerCombo.SelectedIndex();
                    const size_t safeIdx = (idx >= 0 && static_cast<size_t>(idx) < std::size(kAiChatProviders)) ? static_cast<size_t>(idx) : 0;
                    p->_selectedAiChatProvider = safeIdx;
                    const std::wstring trimmed = trimWhitespaceSv(promptBox.Text());
                    if (!trimmed.empty() && kAiChatProviders[safeIdx].copyToClipboard)
                    {
                        copyTextToClipboard(trimmed);
                    }
                    p->_OpenExternalBrowser(p->_BuildAiChatUrl(safeIdx, promptBox.Text()));
                }
            };

            promptBox.KeyDown([weakThis, sendPrompt](auto&&, const WUX::Input::KeyRoutedEventArgs& e) {
                if (e.Key() == Windows::System::VirtualKey::Enter && (GetKeyState(VK_CONTROL) < 0))
                {
                    sendPrompt();
                    if (auto p = weakThis.get())
                    {
                        p->_CloseModalOverlay();
                    }
                    e.Handled(true);
                }
            });

            page->_ShowModalOverlay(L"Ask AI",
                                    panel,
                                    L"Open in Tab",
                                    sendPrompt,
                                    L"Open in Browser",
                                    sendBrowser,
                                    L"Cancel",
                                    promptBox);
        });
    }

    void TerminalPage::_ChatAboutGitHubItem(const GitHubCliHelper::GhItem& item, std::wstring_view groupOverride)
    {
        _EnsureChatGptTemplatesLoaded();
        const std::wstring repo = _ghSelectedRepo.empty() ? L"WillEastbury/SmoofOS" : _ghSelectedRepo;
        const std::wstring numStr = std::to_wstring(item.number);

        std::wstring labelsJoined;
        for (size_t i = 0; i < item.labels.size(); ++i)
        {
            if (i > 0) labelsJoined += L", ";
            labelsJoined += item.labels[i].name;
        }
        const std::wstring url = item.url.empty()
                                     ? (L"https://github.com/" + repo + (item.isPr ? L"/pull/" : L"/issues/") + numStr)
                                     : item.url;

        std::wstring prompt = item.isPr ? _chatGptTemplates.prTemplate : _chatGptTemplates.issueTemplate;
        prompt = applyTemplateToken(std::move(prompt), L"{repo}", repo);
        prompt = applyTemplateToken(std::move(prompt), L"{number}", numStr);
        prompt = applyTemplateToken(std::move(prompt), L"{title}", item.title);
        prompt = applyTemplateToken(std::move(prompt), L"{branch}", item.headRefName);
        prompt = applyTemplateToken(std::move(prompt), L"{draft}", item.isDraft ? L" (Draft)" : L"");
        prompt = applyTemplateToken(std::move(prompt), L"{labels}", labelsJoined.empty() ? L"none" : labelsJoined);
        prompt = applyTemplateToken(std::move(prompt), L"{url}", url);

        const std::wstring titleHint = (item.isPr ? L"ChatGPT: PR#" : L"ChatGPT: #") + numStr;
        _ShowChatGptPromptOverlay(prompt, titleHint, [&]() -> std::wstring {
            if (!groupOverride.empty()) return std::wstring{ groupOverride };
            for (const auto& lbl : item.labels)
            {
                const auto low = toLowerSidebar(lbl.name);
                if (low.rfind(L"swarm:", 0) == 0)
                {
                    const auto sw = AgentSessionEnumerator::detail::TrimW(lbl.name.substr(6));
                    if (!sw.empty()) return sw;
                }
            }
            return {};
        }(), (item.isPr ? L"PR#" : L"#") + numStr);
    }

    void TerminalPage::_ChatAboutAllOpenIssues()
    {
        _EnsureChatGptTemplatesLoaded();
        const std::wstring repo = _ghSelectedRepo.empty() ? L"WillEastbury/SmoofOS" : _ghSelectedRepo;
        std::vector<GitHubCliHelper::GhItem> openIssues;
        for (const auto& iss : _ghIssues)
        {
            if (toLowerSidebar(iss.state) == L"open")
            {
                openIssues.push_back(iss);
            }
        }

        auto applyIssuesTmpl = [this, &repo](const std::vector<GitHubCliHelper::GhItem>& list) {
            std::wstring lines;
            constexpr size_t kMaxListChars = 2900;
            size_t included = 0;
            for (const auto& iss : list)
            {
                std::wstring line = L"- #" + std::to_wstring(iss.number) + L": " + iss.title + L"\n";
                if (lines.size() + line.size() > kMaxListChars && included > 0)
                {
                    lines += L"... and " + std::to_wstring(list.size() - included) + L" more open issues.\n";
                    break;
                }
                lines += line;
                ++included;
            }
            std::wstring prompt = _chatGptTemplates.openIssuesTemplate;
            prompt = applyTemplateToken(std::move(prompt), L"{repo}", repo);
            prompt = applyTemplateToken(std::move(prompt), L"{count}", std::to_wstring(list.size()));
            prompt = applyTemplateToken(std::move(prompt), L"{list}", lines);
            return prompt;
        };

        if (!openIssues.empty())
        {
            _ShowChatGptPromptOverlay(applyIssuesTmpl(openIssues), L"ChatGPT: Open Issues");
            return;
        }

        auto weakThis = get_weak();
        auto dispatcher = Dispatcher();
        if (auto ring = this->GitHubLoadingRing())
        {
            ring.IsActive(true);
            ring.Visibility(WUX::Visibility::Visible);
        }
        if (auto status = this->GitHubStatusText())
        {
            status.Text(winrt::hstring{ L"Fetching open issues for ChatGPT..." });
        }

        std::thread([weakThis, dispatcher, repo]() {
            std::vector<GitHubCliHelper::GhItem> fetched;
            std::wstring err;
            const bool ok = GitHubCliHelper::ListIssues(repo, L"open", 50, fetched, err);
            dispatcher.RunAsync(CoreDispatcherPriority::Normal, [weakThis, repo, ok, fetched = std::move(fetched), err = std::move(err)]() mutable {
                auto p = weakThis.get();
                if (!p) return;
                if (auto ring = p->GitHubLoadingRing())
                {
                    ring.IsActive(false);
                    ring.Visibility(WUX::Visibility::Collapsed);
                }
                if (!ok)
                {
                    if (auto status = p->GitHubStatusText())
                    {
                        status.Text(winrt::hstring{ L"Error: " + err });
                    }
                    p->_ShowChatGptPromptOverlay(L"Let's discuss open issues in " + repo + L" (failed to fetch list via gh: " + err + L").",
                                                 L"ChatGPT: Open Issues");
                    return;
                }
                p->_ShowChatGptPromptOverlay(formatOpenIssuesChatPrompt(repo, fetched), L"ChatGPT: Open Issues");
            });
        }).detach();
    }

    void TerminalPage::_ChatAboutUnmergedPrs()
    {
        _EnsureChatGptTemplatesLoaded();
        const std::wstring repo = _ghSelectedRepo.empty() ? L"WillEastbury/SmoofOS" : _ghSelectedRepo;
        std::vector<GitHubCliHelper::GhItem> openPrs;
        for (const auto& pr : _ghPrs)
        {
            if (toLowerSidebar(pr.state) == L"open")
            {
                openPrs.push_back(pr);
            }
        }

        auto applyPrsTmpl = [this, &repo](const std::vector<GitHubCliHelper::GhItem>& list) {
            std::wstring lines;
            constexpr size_t kMaxListChars = 2900;
            size_t included = 0;
            for (const auto& pr : list)
            {
                std::wstring line = L"- PR #" + std::to_wstring(pr.number);
                if (pr.isDraft) line += L" [DRAFT]";
                if (!pr.headRefName.empty()) line += L" (" + pr.headRefName + L")";
                line += L": " + pr.title + L"\n";
                if (lines.size() + line.size() > kMaxListChars && included > 0)
                {
                    lines += L"... and " + std::to_wstring(list.size() - included) + L" more unmerged PRs.\n";
                    break;
                }
                lines += line;
                ++included;
            }
            std::wstring prompt = _chatGptTemplates.unmergedPrsTemplate;
            prompt = applyTemplateToken(std::move(prompt), L"{repo}", repo);
            prompt = applyTemplateToken(std::move(prompt), L"{count}", std::to_wstring(list.size()));
            prompt = applyTemplateToken(std::move(prompt), L"{list}", lines);
            return prompt;
        };

        if (!openPrs.empty())
        {
            _ShowChatGptPromptOverlay(applyPrsTmpl(openPrs), L"ChatGPT: Unmerged PRs");
            return;
        }

        auto weakThis = get_weak();
        auto dispatcher = Dispatcher();
        if (auto ring = this->GitHubLoadingRing())
        {
            ring.IsActive(true);
            ring.Visibility(WUX::Visibility::Visible);
        }
        if (auto status = this->GitHubStatusText())
        {
            status.Text(winrt::hstring{ L"Fetching unmerged PRs for ChatGPT..." });
        }

        std::thread([weakThis, dispatcher, repo]() {
            std::vector<GitHubCliHelper::GhItem> fetched;
            std::wstring err;
            const bool ok = GitHubCliHelper::ListPullRequests(repo, L"open", 50, fetched, err);
            dispatcher.RunAsync(CoreDispatcherPriority::Normal, [weakThis, repo, ok, fetched = std::move(fetched), err = std::move(err)]() mutable {
                auto p = weakThis.get();
                if (!p) return;
                if (auto ring = p->GitHubLoadingRing())
                {
                    ring.IsActive(false);
                    ring.Visibility(WUX::Visibility::Collapsed);
                }
                if (!ok)
                {
                    if (auto status = p->GitHubStatusText())
                    {
                        status.Text(winrt::hstring{ L"Error: " + err });
                    }
                    p->_ShowChatGptPromptOverlay(L"Let's discuss unmerged PRs in " + repo + L" (failed to fetch list via gh: " + err + L").",
                                                 L"ChatGPT: Unmerged PRs");
                    return;
                }
                p->_ShowChatGptPromptOverlay(formatUnmergedPrsChatPrompt(repo, fetched), L"ChatGPT: Unmerged PRs");
            });
        }).detach();
    }

    void TerminalPage::_LaunchAgentSession(const AgentSessionEnumerator::AgentSessionInfo& session, bool yolo)
    {
        NewTerminalArgs args;
        args.Commandline(winrt::hstring{ session.BuildLaunchCommand(yolo) });
        if (!session.workingDir.empty())
        {
            std::error_code ec;
            if (std::filesystem::exists(session.workingDir, ec))
            {
                args.StartingDirectory(winrt::hstring{ session.workingDir });
            }
        }
        args.TabTitle(winrt::hstring{ session.title });

        auto pane = _MakePane(args);
        if (!pane)
        {
            return;
        }
        auto tab = _CreateNewTabFromPane(pane);
        if (auto tabImpl = _GetTabImpl(tab))
        {
            tabImpl->SetManagedAgent(true);
            tabImpl->SetTabText(winrt::hstring{ session.title });
            tabImpl->SetTabMetadata(winrt::hstring{ session.issueHint },
                                    winrt::hstring{ session.workingDir },
                                    winrt::hstring{ session.agentShort });
            tabImpl->SetBoundAgentSession(session.agentShort, session.id, yolo);
            _SaveManagedAgentsManifest();
        }
    }

    void TerminalPage::_ShowAgentSessionPicker()
    {
        auto weakThis = get_weak();

        Dispatcher().RunAsync(CoreDispatcherPriority::Normal, [weakThis]() {
            auto self = weakThis.get();
            if (!self)
                return;

            auto rootPanel = WUX::Controls::StackPanel();
            rootPanel.Spacing(8);
            rootPanel.MinWidth(560);

            // Top filter bar: [Agent ComboBox | Search TextBox | YOLO CheckBox]
            auto filterGrid = WUX::Controls::Grid();
            WUX::Controls::ColumnDefinition agentCol;
            agentCol.Width(WUX::GridLengthHelper::Auto());
            WUX::Controls::ColumnDefinition searchCol;
            searchCol.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
            WUX::Controls::ColumnDefinition yoloCol;
            yoloCol.Width(WUX::GridLengthHelper::Auto());
            filterGrid.ColumnDefinitions().Append(agentCol);
            filterGrid.ColumnDefinitions().Append(searchCol);
            filterGrid.ColumnDefinitions().Append(yoloCol);

            auto agentCombo = WUX::Controls::ComboBox();
            agentCombo.MinWidth(130);
            agentCombo.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 8, 0));
            agentCombo.Items().Append(winrt::box_value(L"All Agents"));
            agentCombo.Items().Append(winrt::box_value(L"Grok"));
            agentCombo.Items().Append(winrt::box_value(L"Antigravity"));
            agentCombo.Items().Append(winrt::box_value(L"OpenCode"));
            agentCombo.Items().Append(winrt::box_value(L"Codex"));
            agentCombo.Items().Append(winrt::box_value(L"Copilot"));
            agentCombo.Items().Append(winrt::box_value(L"Claude"));
            agentCombo.SelectedIndex(0);
            WUX::Controls::Grid::SetColumn(agentCombo, 0);
            filterGrid.Children().Append(agentCombo);

            auto searchBox = WUX::Controls::TextBox();
            searchBox.PlaceholderText(L"Filter by title, folder, issue...");
            searchBox.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 8, 0));
            WUX::Controls::Grid::SetColumn(searchBox, 1);
            filterGrid.Children().Append(searchBox);

            auto yoloCheck = WUX::Controls::CheckBox();
            yoloCheck.Content(winrt::box_value(L"Auto-approve / YOLO"));
            yoloCheck.IsChecked(true);
            yoloCheck.VerticalAlignment(WUX::VerticalAlignment::Center);
            WUX::Controls::Grid::SetColumn(yoloCheck, 2);
            filterGrid.Children().Append(yoloCheck);

            rootPanel.Children().Append(filterGrid);

            // Loading status
            auto loadingPanel = WUX::Controls::StackPanel();
            loadingPanel.Orientation(WUX::Controls::Orientation::Horizontal);
            loadingPanel.Spacing(8);
            auto loadingRing = Microsoft::UI::Xaml::Controls::ProgressRing();
            loadingRing.Width(16);
            loadingRing.Height(16);
            loadingRing.IsActive(true);
            auto loadingText = WUX::Controls::TextBlock();
            loadingText.Text(L"Scanning sessions (Grok, Antigravity, OpenCode, Codex, Copilot)...");
            loadingText.VerticalAlignment(WUX::VerticalAlignment::Center);
            loadingPanel.Children().Append(loadingRing);
            loadingPanel.Children().Append(loadingText);
            rootPanel.Children().Append(loadingPanel);

            auto emptyText = WUX::Controls::TextBlock();
            emptyText.Text(L"No matching sessions found.");
            emptyText.Opacity(0.7);
            emptyText.Visibility(WUX::Visibility::Collapsed);
            rootPanel.Children().Append(emptyText);

            auto listView = WUX::Controls::ListView();
            listView.MaxHeight(360);
            listView.SelectionMode(WUX::Controls::ListViewSelectionMode::Single);
            rootPanel.Children().Append(listView);

            auto allSessions = std::make_shared<std::vector<AgentSessionEnumerator::AgentSessionInfo>>();
            auto filteredSessions = std::make_shared<std::vector<AgentSessionEnumerator::AgentSessionInfo>>();
            auto primaryBtnHolder = std::make_shared<WUX::Controls::Button>(nullptr);

            auto rebuildList = [allSessions, filteredSessions, agentCombo, searchBox, listView, emptyText, primaryBtnHolder]() {
                const int agentIdx = agentCombo.SelectedIndex();
                std::wstring query{ searchBox.Text() };
                std::transform(query.begin(), query.end(), query.begin(), [](wchar_t c) {
                    return static_cast<wchar_t>(std::towlower(c));
                });

                filteredSessions->clear();
                auto items = listView.Items();
                items.Clear();

                for (const auto& s : *allSessions)
                {
                    if (agentIdx > 0 && static_cast<int>(s.agent) != (agentIdx - 1))
                    {
                        continue;
                    }
                    if (!query.empty())
                    {
                        auto containsCI = [&query](const std::wstring& hay) {
                            std::wstring lower = hay;
                            std::transform(lower.begin(), lower.end(), lower.begin(), [](wchar_t c) {
                                return static_cast<wchar_t>(std::towlower(c));
                            });
                            return lower.find(query) != std::wstring::npos;
                        };
                        if (!containsCI(s.title) && !containsCI(s.workingDir) && !containsCI(s.repoOrFolder) &&
                            !containsCI(s.issueHint) && !containsCI(s.agentLabel) && !containsCI(s.agentShort))
                        {
                            continue;
                        }
                    }

                    filteredSessions->push_back(s);

                    // 2-line row: Line 1 = [AgentBadge] Title, Line 2 = Folder | Issue | Timestamp
                    auto stack = WUX::Controls::StackPanel();
                    stack.Spacing(2);
                    stack.Padding(WUX::ThicknessHelper::FromLengths(2, 4, 2, 4));

                    auto line1 = WUX::Controls::Grid();
                    WUX::Controls::ColumnDefinition c1;
                    c1.Width(WUX::GridLengthHelper::Auto());
                    WUX::Controls::ColumnDefinition c2;
                    c2.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
                    line1.ColumnDefinitions().Append(c1);
                    line1.ColumnDefinitions().Append(c2);

                    auto badge = WUX::Controls::Border();
                    badge.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(3));
                    badge.Padding(WUX::ThicknessHelper::FromLengths(5, 0, 5, 1));
                    badge.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 6, 0));
                    badge.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(50, 100, 180, 255) });
                    badge.VerticalAlignment(WUX::VerticalAlignment::Center);
                    auto badgeText = WUX::Controls::TextBlock();
                    badgeText.Text(winrt::hstring{ s.agentLabel });
                    badgeText.FontSize(10.5);
                    badgeText.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
                    badge.Child(badgeText);
                    WUX::Controls::Grid::SetColumn(badge, 0);
                    line1.Children().Append(badge);

                    auto tText = WUX::Controls::TextBlock();
                    tText.Text(winrt::hstring{ s.title });
                    tText.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
                    tText.TextTrimming(WUX::TextTrimming::CharacterEllipsis);
                    tText.MaxLines(1);
                    WUX::Controls::Grid::SetColumn(tText, 1);
                    line1.Children().Append(tText);

                    auto line2 = WUX::Controls::StackPanel();
                    line2.Orientation(WUX::Controls::Orientation::Horizontal);
                    line2.Spacing(8);

                    if (!s.repoOrFolder.empty())
                    {
                        auto fText = WUX::Controls::TextBlock();
                        fText.Text(winrt::hstring{ s.repoOrFolder });
                        fText.FontSize(11);
                        fText.Opacity(0.75);
                        line2.Children().Append(fText);
                    }
                    if (!s.issueHint.empty())
                    {
                        auto iBadge = WUX::Controls::Border();
                        iBadge.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(3));
                        iBadge.Padding(WUX::ThicknessHelper::FromLengths(4, 0, 4, 1));
                        iBadge.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(72, 255, 193, 7) });
                        auto iText = WUX::Controls::TextBlock();
                        iText.Text(winrt::hstring{ s.issueHint });
                        iText.FontSize(10);
                        iText.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
                        iBadge.Child(iText);
                        line2.Children().Append(iBadge);
                    }
                    if (!s.updatedDisplay.empty())
                    {
                        auto timeText = WUX::Controls::TextBlock();
                        timeText.Text(winrt::hstring{ s.updatedDisplay });
                        timeText.FontSize(11);
                        timeText.Opacity(0.6);
                        line2.Children().Append(timeText);
                    }

                    stack.Children().Append(line1);
                    stack.Children().Append(line2);
                    items.Append(stack);
                }

                emptyText.Visibility(filteredSessions->empty() ? WUX::Visibility::Visible : WUX::Visibility::Collapsed);
                if (!filteredSessions->empty())
                {
                    listView.SelectedIndex(0);
                    if (*primaryBtnHolder) primaryBtnHolder->IsEnabled(true);
                }
                else
                {
                    if (*primaryBtnHolder) primaryBtnHolder->IsEnabled(false);
                }
            };

            listView.SelectionChanged([listView, primaryBtnHolder](auto&&, auto&&) {
                if (*primaryBtnHolder) primaryBtnHolder->IsEnabled(listView.SelectedIndex() >= 0);
            });

            agentCombo.SelectionChanged([rebuildList](auto&&, auto&&) {
                rebuildList();
            });

            searchBox.TextChanged([rebuildList](auto&&, auto&&) {
                rebuildList();
            });

            auto launchSelected = [weakThis, filteredSessions, listView, yoloCheck]() {
                if (auto p = weakThis.get())
                {
                    const auto idx = listView.SelectedIndex();
                    if (idx >= 0 && static_cast<size_t>(idx) < filteredSessions->size())
                    {
                        const bool isYolo = yoloCheck.IsChecked() && yoloCheck.IsChecked().Value();
                        p->_LaunchAgentSession((*filteredSessions)[static_cast<size_t>(idx)], isYolo);
                    }
                }
            };

            listView.DoubleTapped([weakThis, launchSelected](auto&&, auto&&) {
                launchSelected();
                if (auto p = weakThis.get())
                {
                    p->_CloseModalOverlay();
                }
            });

            // Scan sessions off the UI thread and populate when ready
            auto dispatcher = self->Dispatcher();
            std::thread([dispatcher, allSessions, loadingPanel, loadingRing, rebuildList]() {
                auto results = AgentSessionEnumerator::EnumerateAll();
                dispatcher.RunAsync(CoreDispatcherPriority::Normal,
                    [allSessions, results = std::move(results), loadingPanel, loadingRing, rebuildList]() mutable {
                        *allSessions = std::move(results);
                        loadingRing.IsActive(false);
                        loadingPanel.Visibility(WUX::Visibility::Collapsed);
                        rebuildList();
                    });
            }).detach();

            WUX::Controls::Button primaryBtn{ nullptr };
            self->_ShowModalOverlay(L"Resume Agent Session",
                                    rootPanel,
                                    L"Resume",
                                    launchSelected,
                                    L"",
                                    nullptr,
                                    L"Cancel",
                                    searchBox,
                                    &primaryBtn);
            *primaryBtnHolder = primaryBtn;
            if (primaryBtn)
            {
                primaryBtn.IsEnabled(false);
            }
        });
    }

    // ─── WebView Browser Tab ────────────────────────────────────────────────
    winrt::TerminalApp::Tab TerminalPage::_CreateWebViewTab(const winrt::hstring& url,
                                                            const winrt::hstring& title,
                                                            std::wstring_view issueOverride,
                                                            std::wstring_view groupOverride)
    {
        auto webContent = winrt::make<WebViewPaneContent>(url, title);
        auto pane = std::make_shared<Pane>(webContent);
        auto tab = _CreateNewTabFromPane(pane);
        if (tab)
        {
            if (auto tabImpl = _GetTabImpl(tab))
            {
                tabImpl->SetTabMetadata(winrt::hstring{ issueOverride }, L"", L"Web", winrt::hstring{ groupOverride });
            }
            if (!groupOverride.empty())
            {
                _collapsedSidebarGroups.erase(std::wstring{ groupOverride });
                _RebuildVerticalTabSidebar();
            }
        }
        return tab;
    }

    // ─── GitHub PRs & Issues Sidebar (via gh CLI) ───────────────────────────
    namespace
    {
        Windows::UI::Color parseHexColorOrDefault(std::wstring_view hex, Windows::UI::Color fallback)
        {
            if (hex.size() == 7 && hex.front() == L'#')
            {
                hex.remove_prefix(1);
            }
            if (hex.size() != 6)
            {
                return fallback;
            }
            auto hexVal = [](wchar_t c) -> int {
                if (c >= L'0' && c <= L'9') return c - L'0';
                if (c >= L'a' && c <= L'f') return 10 + (c - L'a');
                if (c >= L'A' && c <= L'F') return 10 + (c - L'A');
                return -1;
            };
            int vals[6]{};
            for (int i = 0; i < 6; ++i)
            {
                vals[i] = hexVal(hex[static_cast<size_t>(i)]);
                if (vals[i] < 0)
                {
                    return fallback;
                }
            }
            const auto r = static_cast<uint8_t>((vals[0] << 4) | vals[1]);
            const auto g = static_cast<uint8_t>((vals[2] << 4) | vals[3]);
            const auto b = static_cast<uint8_t>((vals[4] << 4) | vals[5]);
            return Windows::UI::ColorHelper::FromArgb(255, r, g, b);
        }

        Windows::UI::Color getGhStateColor(const GitHubCliHelper::GhItem& item)
        {
            const auto st = toLowerSidebar(item.state);
            if (item.isDraft && st == L"open")
            {
                return Windows::UI::ColorHelper::FromArgb(255, 148, 163, 184);
            }
            if (st == L"merged")
            {
                return Windows::UI::ColorHelper::FromArgb(255, 168, 85, 247);
            }
            if (st == L"closed")
            {
                return item.isPr
                           ? Windows::UI::ColorHelper::FromArgb(255, 239, 68, 68)
                           : Windows::UI::ColorHelper::FromArgb(255, 168, 85, 247);
            }
            return Windows::UI::ColorHelper::FromArgb(255, 34, 197, 94);
        }

        WUX::Controls::Button makeCompactGhBtn(const wchar_t* glyph, const wchar_t* tooltip, Windows::UI::Color tint)
        {
            auto btn = WUX::Controls::Button();
            btn.Padding(WUX::ThicknessHelper::FromLengths(4, 2, 4, 2));
            btn.MinWidth(22);
            btn.MinHeight(20);
            btn.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(40, tint.R, tint.G, tint.B) });
            btn.BorderThickness(WUX::ThicknessHelper::FromUniformLength(0));
            WUX::Controls::FontIcon icon;
            icon.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
            icon.Glyph(glyph);
            icon.FontSize(10);
            icon.Foreground(WUX::Media::SolidColorBrush{ tint });
            btn.Content(icon);
            WUX::Controls::ToolTipService::SetToolTip(btn, winrt::box_value(tooltip));
            return btn;
        }
    }

    namespace
    {
        enum class WatchdogOutcome
        {
            Unknown,
            Blocked,
            ReadyToPr,
            PrReady,
            NotFinished
        };

        WatchdogOutcome parseWatchdogReply(const std::wstring& rawPty,
                                           std::wstring& outPrNumber,
                                           std::wstring& outPrUrl)
        {
            outPrNumber.clear();
            outPrUrl.clear();

            const std::wstring clean = AgentSessionEnumerator::StripAnsiEscapes(rawPty);
            const std::wstring cleanLow = toLowerSidebar(clean);

            // Slice strictly after our last prompt marker so we never match our own prompt text.
            size_t startPos = 0;
            if (const auto markerPos = cleanLow.rfind(L"[wd-check]"); markerPos != std::wstring::npos)
            {
                const auto promptEnd = cleanLow.find(L"outcome: not_finished", markerPos);
                if (promptEnd != std::wstring::npos)
                {
                    startPos = promptEnd + 21;
                }
                else
                {
                    const auto nl = cleanLow.find_first_of(L"\r\n", markerPos);
                    startPos = (nl != std::wstring::npos) ? (nl + 1) : (markerPos + 10);
                }
            }
            if (startPos >= clean.size())
            {
                return WatchdogOutcome::Unknown;
            }

            const std::wstring reply = AgentSessionEnumerator::detail::TrimW(clean.substr(startPos));
            const std::wstring replyLow = toLowerSidebar(reply);
            if (replyLow.empty())
            {
                return WatchdogOutcome::Unknown;
            }

            // Extract PR URL / number if present in the reply
            if (const auto urlPos = replyLow.find(L"https://github.com/"); urlPos != std::wstring::npos)
            {
                const auto pullPos = replyLow.find(L"/pull/", urlPos);
                if (pullPos != std::wstring::npos)
                {
                    size_t endPos = pullPos + 6;
                    std::wstring digits;
                    while (endPos < reply.size() && reply[endPos] >= L'0' && reply[endPos] <= L'9')
                    {
                        digits.push_back(reply[endPos]);
                        ++endPos;
                    }
                    if (!digits.empty())
                    {
                        outPrUrl = reply.substr(urlPos, endPos - urlPos);
                        outPrNumber = L"#" + digits;
                    }
                }
            }
            if (outPrNumber.empty())
            {
                const auto hashPos = reply.find(L'#');
                if (hashPos != std::wstring::npos && hashPos + 1 < reply.size() &&
                    reply[hashPos + 1] >= L'0' && reply[hashPos + 1] <= L'9')
                {
                    size_t endPos = hashPos + 1;
                    std::wstring digits;
                    while (endPos < reply.size() && reply[endPos] >= L'0' && reply[endPos] <= L'9')
                    {
                        digits.push_back(reply[endPos]);
                        ++endPos;
                    }
                    if (!digits.empty())
                    {
                        outPrNumber = L"#" + digits;
                    }
                }
            }

            // Take the LAST matching structured outcome token in the reply slice
            struct Token { const wchar_t* text; WatchdogOutcome outcome; };
            static constexpr Token kTokens[] = {
                { L"outcome: pr_ready", WatchdogOutcome::PrReady },
                { L"pr_ready", WatchdogOutcome::PrReady },
                { L"pr is ready", WatchdogOutcome::PrReady },
                { L"outcome: ready_to_pr", WatchdogOutcome::ReadyToPr },
                { L"ready_to_pr", WatchdogOutcome::ReadyToPr },
                { L"ready to pr", WatchdogOutcome::ReadyToPr },
                { L"outcome: blocked", WatchdogOutcome::Blocked },
                { L"outcome: not_finished", WatchdogOutcome::NotFinished },
                { L"not_finished", WatchdogOutcome::NotFinished },
                { L"not finished", WatchdogOutcome::NotFinished },
            };

            size_t bestPos = std::wstring::npos;
            WatchdogOutcome bestOutcome = WatchdogOutcome::Unknown;
            for (const auto& tok : kTokens)
            {
                const auto p = replyLow.rfind(tok.text);
                if (p != std::wstring::npos && (bestPos == std::wstring::npos || p > bestPos))
                {
                    bestPos = p;
                    bestOutcome = tok.outcome;
                }
            }
            if (bestOutcome != WatchdogOutcome::Unknown)
            {
                return bestOutcome;
            }

            // Fallback keyword matching
            if (!outPrUrl.empty() || (replyLow.find(L"github.com/") != std::wstring::npos && replyLow.find(L"/pull/") != std::wstring::npos))
            {
                return WatchdogOutcome::PrReady;
            }
            if (replyLow.find(L"ready for pr") != std::wstring::npos || replyLow.find(L"ready to open a pr") != std::wstring::npos)
            {
                return WatchdogOutcome::ReadyToPr;
            }
            if (replyLow.find(L"blocked") != std::wstring::npos ||
                replyLow.find(L"waiting for your") != std::wstring::npos ||
                replyLow.find(L"need your decision") != std::wstring::npos)
            {
                return WatchdogOutcome::Blocked;
            }
            return WatchdogOutcome::NotFinished;
        }

        bool isWatchdogAgentTab(const winrt::com_ptr<Tab>& t)
        {
            if (!t) return false;
            if (t->IsManagedAgent()) return true;
            const std::wstring cmdLow = toLowerSidebar(t->GetEffectiveAgentCommand());
            if (cmdLow.empty() || cmdLow == L"web") return false;
            return (cmdLow.find(L"agy") != std::wstring::npos ||
                    cmdLow.find(L"antigravity") != std::wstring::npos ||
                    cmdLow.find(L"grok") != std::wstring::npos ||
                    cmdLow.find(L"claude") != std::wstring::npos ||
                    cmdLow.find(L"codex") != std::wstring::npos ||
                    cmdLow.find(L"copilot") != std::wstring::npos ||
                    cmdLow.find(L"opencode") != std::wstring::npos);
        }

        std::wstring formatWatchdogTimestamp()
        {
            SYSTEMTIME st{};
            GetLocalTime(&st);
            wchar_t buf[16];
            swprintf_s(buf, L"%02u:%02u:%02u", st.wHour, st.wMinute, st.wSecond);
            return buf;
        }
    }

    void TerminalPage::_UpdateSidebarModeUI()
    {
        const bool isGh = (_sidebarPanelMode == SidebarPanelMode::GitHub);
        const bool isPios = (_sidebarPanelMode == SidebarPanelMode::Pios);
        const bool isWd = (_sidebarPanelMode == SidebarPanelMode::Watchdog);
        const bool flyoutOpen = (isGh || isPios || isWd);

        if (auto flyout = this->ToolFlyoutDrawer())
        {
            flyout.Visibility(flyoutOpen ? WUX::Visibility::Visible : WUX::Visibility::Collapsed);
        }
        if (auto title = this->ToolFlyoutTitleText())
        {
            title.Text(isGh ? L"GitHub PRs & Issues" : (isPios ? L"PIOS Cluster" : (isWd ? L"Agent Watchdog" : L"")));
        }
        if (auto ghPanel = this->GitHubSidebarPanel())
        {
            ghPanel.Visibility(isGh ? WUX::Visibility::Visible : WUX::Visibility::Collapsed);
        }
        if (auto piosPanel = this->PiosSidebarPanel())
        {
            piosPanel.Visibility(isPios ? WUX::Visibility::Visible : WUX::Visibility::Collapsed);
        }
        if (auto wdPanel = this->WatchdogSidebarPanel())
        {
            wdPanel.Visibility(isWd ? WUX::Visibility::Visible : WUX::Visibility::Collapsed);
        }

        bool anyAttention = false;
        for (const auto& kv : _watchdogStates)
        {
            if (kv.second.phase == WatchdogPhase::NeedsAttention)
            {
                anyAttention = true;
                break;
            }
        }

        const auto activeBg = WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(255, 0, 120, 212) };
        const auto attentionBg = WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(255, 217, 119, 6) };
        const auto armedBg = WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(80, 34, 197, 94) };
        const auto activeFg = WUX::Media::SolidColorBrush{ Windows::UI::Colors::White() };
        const auto inactiveBg = WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(0, 255, 255, 255) };
        const auto inactiveFg = WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(220, 230, 230, 230) };

        if (auto ghBtn = this->SidebarGitHubModeButton())
        {
            ghBtn.Background(isGh ? activeBg : inactiveBg);
            ghBtn.Foreground(isGh ? activeFg : inactiveFg);
        }
        if (auto piosBtn = this->SidebarPiosModeButton())
        {
            piosBtn.Background(isPios ? activeBg : inactiveBg);
            piosBtn.Foreground(isPios ? activeFg : inactiveFg);
        }
        if (auto wdBtn = this->SidebarWatchdogModeButton())
        {
            wdBtn.Background(anyAttention ? attentionBg : (isWd ? activeBg : (_watchdogEnabled ? armedBg : inactiveBg)));
            wdBtn.Foreground((anyAttention || isWd) ? activeFg : inactiveFg);
        }
        _UpdatePiosAutoRefreshTimer();
    }

    void TerminalPage::_UpdatePiosAutoRefreshTimer()
    {
        if (_sidebarPanelMode == SidebarPanelMode::Pios)
        {
            if (!_piosAutoRefreshTimer)
            {
                _piosAutoRefreshTimer = WUX::DispatcherTimer();
                _piosAutoRefreshTimer.Interval(std::chrono::seconds(15));
                auto weakThis = get_weak();
                _piosAutoRefreshTimer.Tick([weakThis](auto&&, auto&&) {
                    if (auto p = weakThis.get(); p && p->_sidebarPanelMode == SidebarPanelMode::Pios)
                    {
                        p->_RefreshPiosNodes();
                    }
                });
            }
            if (!_piosAutoRefreshTimer.IsEnabled())
            {
                _piosAutoRefreshTimer.Start();
            }
        }
        else if (_piosAutoRefreshTimer && _piosAutoRefreshTimer.IsEnabled())
        {
            _piosAutoRefreshTimer.Stop();
        }
    }

    void TerminalPage::_OnSidebarTabsModeClick(const IInspectable& /*sender*/, const WUX::RoutedEventArgs& /*eventArgs*/)
    {
        _sidebarPanelMode = SidebarPanelMode::Tabs;
        _UpdateSidebarModeUI();
    }

    void TerminalPage::_OnSidebarGitHubModeClick(const IInspectable& /*sender*/, const WUX::RoutedEventArgs& /*eventArgs*/)
    {
        _sidebarPanelMode = (_sidebarPanelMode == SidebarPanelMode::GitHub)
                                ? SidebarPanelMode::Tabs
                                : SidebarPanelMode::GitHub;
        _UpdateSidebarModeUI();
        if (_sidebarPanelMode == SidebarPanelMode::GitHub)
        {
            _InitGitHubSidebar();
            if (!_ghHasLoadedOnce)
            {
                _RefreshGitHubTree();
            }
        }
    }

    void TerminalPage::_OnSidebarPiosModeClick(const IInspectable& /*sender*/, const WUX::RoutedEventArgs& /*eventArgs*/)
    {
        _sidebarPanelMode = (_sidebarPanelMode == SidebarPanelMode::Pios)
                                ? SidebarPanelMode::Tabs
                                : SidebarPanelMode::Pios;
        _UpdateSidebarModeUI();
        if (_sidebarPanelMode == SidebarPanelMode::Pios && !_piosHasLoadedOnce)
        {
            _RefreshPiosNodes();
        }
    }

    void TerminalPage::_OnSidebarWatchdogModeClick(const IInspectable& /*sender*/, const WUX::RoutedEventArgs& /*eventArgs*/)
    {
        _sidebarPanelMode = (_sidebarPanelMode == SidebarPanelMode::Watchdog)
                                ? SidebarPanelMode::Tabs
                                : SidebarPanelMode::Watchdog;
        _UpdateSidebarModeUI();
        if (_sidebarPanelMode == SidebarPanelMode::Watchdog)
        {
            _RebuildWatchdogUI();
        }
    }

    void TerminalPage::_OnWatchdogSettingsChanged(const IInspectable& /*sender*/, const WUX::RoutedEventArgs& /*eventArgs*/)
    {
        if (auto chk = this->WatchdogEnabledCheck())
        {
            _watchdogEnabled = chk.IsChecked() && chk.IsChecked().Value();
        }
        if (auto ic = this->WatchdogIntervalCombo())
        {
            switch (ic.SelectedIndex())
            {
            case 0: _watchdogIntervalSec = 30; break;
            case 1: _watchdogIntervalSec = 60; break;
            case 2: _watchdogIntervalSec = 120; break;
            case 3: _watchdogIntervalSec = 300; break;
            default: _watchdogIntervalSec = 60; break;
            }
        }
        if (auto nc = this->WatchdogMaxNudgesCombo())
        {
            _watchdogMaxNudges = (nc.SelectedIndex() == 0) ? 3 : 4;
        }
        _EnsureWatchdogTimer();
        _UpdateSidebarModeUI();
        _RebuildWatchdogUI();
        _RebuildVerticalTabSidebar();
    }

    void TerminalPage::_OnWatchdogScanNowClick(const IInspectable& /*sender*/, const WUX::RoutedEventArgs& /*eventArgs*/)
    {
        _RunWatchdogTick(true);
    }

    void TerminalPage::_EnsureWatchdogTimer()
    {
        bool anyChecking = false;
        for (const auto& kv : _watchdogStates)
        {
            if (kv.second.phase == WatchdogPhase::Checking)
            {
                anyChecking = true;
                break;
            }
        }

        if (_watchdogEnabled || anyChecking)
        {
            if (!_watchdogTimer)
            {
                _watchdogTimer = WUX::DispatcherTimer();
                _watchdogTimer.Interval(std::chrono::seconds(5));
                auto weakThis = get_weak();
                _watchdogTimer.Tick([weakThis](auto&&, auto&&) {
                    if (auto p = weakThis.get())
                    {
                        p->_RunWatchdogTick(false);
                    }
                });
            }
            if (!_watchdogTimer.IsEnabled())
            {
                _watchdogTimer.Start();
            }
        }
        else if (_watchdogTimer && _watchdogTimer.IsEnabled())
        {
            _watchdogTimer.Stop();
        }
    }

    void TerminalPage::_SendInputToTab(winrt::com_ptr<Tab> tab, const std::wstring& text)
    {
        if (!tab) return;
        auto ctrl = tab->GetActiveTerminalControl();
        if (!ctrl) return;
        ctrl.SendInput(winrt::hstring{ text });

        auto timer = WUX::DispatcherTimer();
        timer.Interval(std::chrono::milliseconds(80));
        timer.Tick([timer, ctrl](auto&&, auto&&) {
            timer.Stop();
            try
            {
                ctrl.SendInput(L"\r");
            }
            catch (...) {}
        });
        timer.Start();
    }

    void TerminalPage::_AppendWatchdogLog(const std::wstring& entry)
    {
        _watchdogLog.insert(_watchdogLog.begin(), formatWatchdogTimestamp() + L"  " + entry);
        if (_watchdogLog.size() > 30)
        {
            _watchdogLog.resize(30);
        }
    }

    void TerminalPage::_RunWatchdogTick(bool forceScanIdle)
    {
        const uint64_t nowTick = GetTickCount64();
        const uint64_t intervalMs = static_cast<uint64_t>(_watchdogIntervalSec) * 1000;

        std::unordered_set<uintptr_t> liveKeys;
        std::vector<winrt::com_ptr<Tab>> agentTabs;
        for (uint32_t i = 0; i < _tabs.Size(); ++i)
        {
            auto t = _GetTabImpl(_tabs.GetAt(i));
            if (!t) continue;
            liveKeys.insert(reinterpret_cast<uintptr_t>(t.get()));
            if (isWatchdogAgentTab(t))
            {
                agentTabs.push_back(t);
            }
        }
        for (auto it = _watchdogStates.begin(); it != _watchdogStates.end();)
        {
            if (liveKeys.find(it->first) == liveKeys.end()) it = _watchdogStates.erase(it);
            else ++it;
        }

        for (const auto& t : agentTabs)
        {
            const uintptr_t key = reinterpret_cast<uintptr_t>(t.get());
            auto& st = _watchdogStates[key];
            const std::wstring tabName{ t->GetTabText() };

            const uint64_t lastTick = t->GetLastPtyOutputTick();
            const uint64_t quietMs = (lastTick > 0 && nowTick >= lastTick) ? (nowTick - lastTick) : UINT64_MAX;
            const bool isWorking = (t->GetLiveTurnState() == Tab::AgentTurnState::Working) ||
                                   t->TabStatus().IsProgressRingActive() ||
                                   (quietMs < 6000);

            if (st.phase == WatchdogPhase::Checking)
            {
                const bool gotReply = (t->GetPtyOutputSeq() > st.ptySeqAtSend) && !isWorking && (quietMs >= 6000);
                const bool timedOut = (nowTick - st.lastActionTick) >= 90000;
                if (!gotReply && !timedOut)
                {
                    continue;
                }

                std::wstring prNum;
                std::wstring prUrl;
                const auto outcome = parseWatchdogReply(t->GetRecentPtyOutput(), prNum, prUrl);

                if (outcome == WatchdogOutcome::Blocked)
                {
                    st.phase = WatchdogPhase::Blocked;
                    st.lastOutcome = L"Blocked";
                    st.lastActionTick = nowTick;
                    _AppendWatchdogLog(tabName + L": Blocked — leaving alone");
                }
                else if (outcome == WatchdogOutcome::ReadyToPr)
                {
                    st.phase = WatchdogPhase::RequestedPr;
                    st.lastOutcome = L"Ready to PR";
                    st.ptySeqAtSend = t->GetPtyOutputSeq();
                    st.lastActionTick = nowTick;
                    _SendInputToTab(t, L"Please commit your changes, push your branch, and open a pull request on main (referencing the issue and summarizing verification). When the PR is open, reply with OUTCOME: PR_READY and the PR number/URL.");
                    _AppendWatchdogLog(tabName + L": Ready to PR — asked agent to open PR");
                }
                else if (outcome == WatchdogOutcome::PrReady)
                {
                    st.phase = WatchdogPhase::PrReviewFired;
                    st.lastOutcome = prNum.empty() ? L"PR is ready" : (L"PR Ready " + prNum);
                    st.lastActionTick = nowTick;

                    if (prNum.empty())
                    {
                        for (const auto& r : t->GetCapturedGitHubRefs())
                        {
                            if (r.isPr && r.number > 0)
                            {
                                prNum = L"#" + std::to_wstring(r.number);
                                break;
                            }
                        }
                    }

                    const std::wstring repo = t->GetLiveRepoSlug().empty()
                                                  ? (_ghSelectedRepo.empty() ? L"repo" : _ghSelectedRepo)
                                                  : t->GetLiveRepoSlug();
                    const std::wstring branch{ t->GetLiveGitBranch() };
                    std::wstring url = prUrl;
                    if (url.empty() && !prNum.empty() && prNum.front() == L'#' && !t->GetLiveRepoSlug().empty())
                    {
                        url = L"https://github.com/" + t->GetLiveRepoSlug() + L"/pull/" + prNum.substr(1);
                    }

                    std::wstring reviewPrompt =
                        L"Please review GitHub PR " + (prNum.empty() ? tabName : prNum) +
                        L" in " + repo + L".\n" +
                        (branch.empty() ? L"" : (L"Branch: " + branch + L"\n")) +
                        (url.empty() ? L"" : (L"URL: " + url + L"\n")) +
                        L"\nReview the design, correctness, edge cases, risks, and merge readiness.";
                    const std::wstring reviewTitle = L"ChatGPT Review: " + (prNum.empty() ? tabName : (repo + L" " + prNum));
                    const std::wstring reviewIssue = !t->GetWorkingIssue().empty()
                                                         ? std::wstring{ t->GetWorkingIssue() }
                                                         : prNum;
                    const std::wstring reviewSwarm{ t->GetGroupName() };
                    _OpenAiChatTab(0, reviewPrompt, reviewTitle, reviewIssue, reviewSwarm);
                    _AppendWatchdogLog(tabName + L": PR is ready — launched ChatGPT review");
                }
                else
                {
                    ++st.notFinishedCount;
                    if (st.notFinishedCount <= _watchdogMaxNudges)
                    {
                        st.phase = WatchdogPhase::NudgedContinue;
                        st.lastOutcome = L"Not Finished (" + std::to_wstring(st.notFinishedCount) + L"/" + std::to_wstring(_watchdogMaxNudges) + L")";
                        st.ptySeqAtSend = t->GetPtyOutputSeq();
                        st.lastActionTick = nowTick;
                        _SendInputToTab(t, L"Stopping mid-task ('Not Finished') is not an acceptable terminal state for a turn. Please continue now and complete the next slice against your spec/issue without stopping until you are Blocked, Ready to PR, or PR is ready.");
                        _AppendWatchdogLog(tabName + L": Not Finished — nudged to continue (" +
                                           std::to_wstring(st.notFinishedCount) + L"/" + std::to_wstring(_watchdogMaxNudges) + L")");
                    }
                    else
                    {
                        st.phase = WatchdogPhase::NeedsAttention;
                        st.lastOutcome = L"Needs Attention!";
                        st.lastActionTick = nowTick;
                        t->SetLiveTurnState(Tab::AgentTurnState::WaitingOnUser);
                        MessageBeep(MB_ICONEXCLAMATION);
                        _AppendWatchdogLog(tabName + L": Stopped " + std::to_wstring(st.notFinishedCount) +
                                           L"x without finishing — signaling attention!");
                    }
                }
                continue;
            }

            if (st.phase == WatchdogPhase::RequestedPr || st.phase == WatchdogPhase::NudgedContinue)
            {
                const bool readyToRecheck =
                    ((t->GetPtyOutputSeq() > st.ptySeqAtSend) && !isWorking && (quietMs >= 12000) && (nowTick - st.lastActionTick) >= intervalMs) ||
                    (forceScanIdle && !isWorking && (quietMs >= 6000));
                if (readyToRecheck)
                {
                    st.phase = WatchdogPhase::Idle;
                }
                else
                {
                    continue;
                }
            }

            if (st.phase == WatchdogPhase::Idle)
            {
                const uint64_t minQuiet = forceScanIdle ? 4000 : 12000;
                const bool due = forceScanIdle || (st.lastActionTick == 0) || ((nowTick - st.lastActionTick) >= intervalMs);
                if ((_watchdogEnabled || forceScanIdle) && !isWorking && quietMs >= minQuiet && due)
                {
                    st.phase = WatchdogPhase::Checking;
                    st.ptySeqAtSend = t->GetPtyOutputSeq();
                    st.lastActionTick = nowTick;
                    st.lastOutcome = L"Checking...";
                    _SendInputToTab(t, L"Status check [WD-CHECK]: Reply with ONE line only using one of these exact codes: OUTCOME: BLOCKED | OUTCOME: READY_TO_PR | OUTCOME: PR_READY #<number> | OUTCOME: NOT_FINISHED");
                    _AppendWatchdogLog(tabName + L": Sent status check");
                }
            }
        }

        _EnsureWatchdogTimer();
        _UpdateSidebarModeUI();
        _RebuildWatchdogUI();
        _RebuildVerticalTabSidebar();
    }

    void TerminalPage::_RebuildWatchdogUI()
    {
        auto agentsList = this->WatchdogAgentsListView();
        auto logList = this->WatchdogLogListView();
        if (!agentsList || !logList)
        {
            return;
        }

        if (auto statusTxt = this->WatchdogStatusText())
        {
            int attentionCount = 0;
            int checkingCount = 0;
            for (const auto& kv : _watchdogStates)
            {
                if (kv.second.phase == WatchdogPhase::NeedsAttention) ++attentionCount;
                else if (kv.second.phase == WatchdogPhase::Checking) ++checkingCount;
            }
            std::wstring s = _watchdogEnabled
                                 ? (L"Auto-Scan ON (every " + std::to_wstring(_watchdogIntervalSec) + L"s, max " + std::to_wstring(_watchdogMaxNudges) + L"x)")
                                 : L"Auto-Scan OFF";
            if (checkingCount > 0) s += L" · " + std::to_wstring(checkingCount) + L" checking";
            if (attentionCount > 0) s += L" · " + std::to_wstring(attentionCount) + L" need attention";
            statusTxt.Text(winrt::hstring{ s });
        }

        agentsList.Items().Clear();
        auto weakThis = get_weak();
        for (uint32_t i = 0; i < _tabs.Size(); ++i)
        {
            auto t = _GetTabImpl(_tabs.GetAt(i));
            if (!isWatchdogAgentTab(t)) continue;

            const uintptr_t key = reinterpret_cast<uintptr_t>(t.get());
            WatchdogTabState st{};
            if (auto it = _watchdogStates.find(key); it != _watchdogStates.end())
            {
                st = it->second;
            }

            std::wstring badgeLabel = L"Idle";
            Windows::UI::Color badgeColor = Windows::UI::ColorHelper::FromArgb(255, 148, 163, 184);
            switch (st.phase)
            {
            case WatchdogPhase::Checking:
                badgeLabel = L"Checking...";
                badgeColor = Windows::UI::ColorHelper::FromArgb(255, 59, 130, 246);
                break;
            case WatchdogPhase::Blocked:
                badgeLabel = L"Blocked";
                badgeColor = Windows::UI::ColorHelper::FromArgb(255, 234, 179, 8);
                break;
            case WatchdogPhase::RequestedPr:
                badgeLabel = L"PR Requested";
                badgeColor = Windows::UI::ColorHelper::FromArgb(255, 16, 185, 129);
                break;
            case WatchdogPhase::PrReviewFired:
                badgeLabel = st.lastOutcome.empty() ? L"PR Review Sent" : st.lastOutcome;
                badgeColor = Windows::UI::ColorHelper::FromArgb(255, 168, 85, 247);
                break;
            case WatchdogPhase::NudgedContinue:
                badgeLabel = L"Nudged " + std::to_wstring(st.notFinishedCount) + L"/" + std::to_wstring(_watchdogMaxNudges);
                badgeColor = Windows::UI::ColorHelper::FromArgb(255, 249, 115, 22);
                break;
            case WatchdogPhase::NeedsAttention:
                badgeLabel = L"Needs Attention!";
                badgeColor = Windows::UI::ColorHelper::FromArgb(255, 239, 68, 68);
                break;
            default:
                break;
            }

            auto card = WUX::Controls::Border();
            card.Padding(WUX::ThicknessHelper::FromLengths(6, 4, 6, 4));
            card.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(4));
            card.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(24, 255, 255, 255) });
            card.Margin(WUX::ThicknessHelper::FromLengths(0, 1, 0, 1));

            auto row = WUX::Controls::Grid();
            WUX::Controls::ColumnDefinition cInfo, cBtns;
            cInfo.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
            cBtns.Width(WUX::GridLengthHelper::Auto());
            row.ColumnDefinitions().Append(cInfo);
            row.ColumnDefinitions().Append(cBtns);

            auto info = WUX::Controls::StackPanel();
            info.Spacing(2);
            auto titleTxt = WUX::Controls::TextBlock();
            titleTxt.Text(t->GetTabText());
            titleTxt.FontSize(11);
            titleTxt.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
            titleTxt.TextTrimming(WUX::TextTrimming::CharacterEllipsis);
            info.Children().Append(titleTxt);

            auto pill = WUX::Controls::Border();
            pill.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(3));
            pill.Padding(WUX::ThicknessHelper::FromLengths(5, 1, 5, 1));
            pill.HorizontalAlignment(WUX::HorizontalAlignment::Left);
            pill.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(52, badgeColor.R, badgeColor.G, badgeColor.B) });
            auto pillTxt = WUX::Controls::TextBlock();
            pillTxt.Text(winrt::hstring{ badgeLabel });
            pillTxt.FontSize(9.5);
            pillTxt.Foreground(WUX::Media::SolidColorBrush{ badgeColor });
            pill.Child(pillTxt);
            info.Children().Append(pill);
            WUX::Controls::Grid::SetColumn(info, 0);
            row.Children().Append(info);

            auto btns = WUX::Controls::StackPanel();
            btns.Orientation(WUX::Controls::Orientation::Horizontal);
            btns.Spacing(3);
            btns.VerticalAlignment(WUX::VerticalAlignment::Center);

            auto weakTab = t->get_weak();
            auto scanBtn = WUX::Controls::Button();
            scanBtn.Content(winrt::box_value(L"Scan"));
            scanBtn.FontSize(9.5);
            scanBtn.Padding(WUX::ThicknessHelper::FromLengths(5, 2, 5, 2));
            scanBtn.MinHeight(20);
            scanBtn.Click([weakThis, weakTab](auto&&, auto&&) {
                auto p = weakThis.get();
                auto tab = weakTab.get();
                if (!p || !tab) return;
                const uintptr_t k = reinterpret_cast<uintptr_t>(tab.get());
                auto& s = p->_watchdogStates[k];
                s.phase = WatchdogPhase::Checking;
                s.ptySeqAtSend = tab->GetPtyOutputSeq();
                s.lastActionTick = GetTickCount64();
                s.lastOutcome = L"Checking...";
                p->_SendInputToTab(tab, L"Status check [WD-CHECK]: Reply with ONE line only using one of these exact codes: OUTCOME: BLOCKED | OUTCOME: READY_TO_PR | OUTCOME: PR_READY #<number> | OUTCOME: NOT_FINISHED");
                p->_AppendWatchdogLog(std::wstring{ tab->GetTabText() } + L": Manual status check sent");
                p->_EnsureWatchdogTimer();
                p->_UpdateSidebarModeUI();
                p->_RebuildWatchdogUI();
                p->_RebuildVerticalTabSidebar();
            });
            btns.Children().Append(scanBtn);

            auto resetBtn = WUX::Controls::Button();
            resetBtn.Content(winrt::box_value(L"Reset"));
            resetBtn.FontSize(9.5);
            resetBtn.Padding(WUX::ThicknessHelper::FromLengths(5, 2, 5, 2));
            resetBtn.MinHeight(20);
            resetBtn.Click([weakThis, weakTab](auto&&, auto&&) {
                auto p = weakThis.get();
                auto tab = weakTab.get();
                if (!p || !tab) return;
                const uintptr_t k = reinterpret_cast<uintptr_t>(tab.get());
                p->_watchdogStates[k] = WatchdogTabState{};
                p->_UpdateSidebarModeUI();
                p->_RebuildWatchdogUI();
                p->_RebuildVerticalTabSidebar();
            });
            btns.Children().Append(resetBtn);

            WUX::Controls::Grid::SetColumn(btns, 1);
            row.Children().Append(btns);
            card.Child(row);
            agentsList.Items().Append(card);
        }

        logList.Items().Clear();
        for (const auto& entry : _watchdogLog)
        {
            auto tb = WUX::Controls::TextBlock();
            tb.Text(winrt::hstring{ entry });
            tb.FontSize(9.5);
            tb.Opacity(0.8);
            tb.TextWrapping(WUX::TextWrapping::Wrap);
            logList.Items().Append(tb);
        }
    }

    void TerminalPage::_OnPiosRefreshClick(const IInspectable& /*sender*/, const WUX::RoutedEventArgs& /*eventArgs*/)
    {
        _RefreshPiosNodes();
    }

    void TerminalPage::_OnPiosOnlineOnlyToggled(const IInspectable& /*sender*/, const WUX::RoutedEventArgs& /*eventArgs*/)
    {
        if (auto cb = this->PiosOnlineOnlyCheck())
        {
            _piosOnlineOnly = cb.IsChecked() && cb.IsChecked().Value();
        }
        _RebuildPiosNodesUI();
    }

    void TerminalPage::_RefreshPiosNodes()
    {
        _piosHasLoadedOnce = true;
        const uint64_t gen = ++_piosScanGeneration;

        if (auto ring = this->PiosLoadingRing())
        {
            ring.IsActive(true);
            ring.Visibility(WUX::Visibility::Visible);
        }
        if (auto status = this->PiosStatusText())
        {
            status.Text(L"Scanning 192.168.0.200–210...");
        }

        auto weakThis = get_weak();
        auto dispatcher = Dispatcher();
        std::thread([weakThis, dispatcher, gen]() {
            auto nodes = PiosClusterHelper::ScanNodeRange(200, 210);
            dispatcher.RunAsync(CoreDispatcherPriority::Normal, [weakThis, gen, nodes = std::move(nodes)]() mutable {
                auto page = weakThis.get();
                if (!page || page->_piosScanGeneration != gen)
                {
                    return;
                }
                if (auto ring = page->PiosLoadingRing())
                {
                    ring.IsActive(false);
                    ring.Visibility(WUX::Visibility::Collapsed);
                }
                page->_piosNodes = std::move(nodes);
                int onlineCount = 0;
                int totalGpus = 0;
                int totalNvme = 0;
                for (const auto& n : page->_piosNodes)
                {
                    if (n.online)
                    {
                        ++onlineCount;
                        totalGpus += static_cast<int>(n.gpus.size());
                        if (n.hasNvme) ++totalNvme;
                    }
                }
                if (auto status = page->PiosStatusText())
                {
                    std::wstring msg = std::to_wstring(onlineCount) + L"/" + std::to_wstring(page->_piosNodes.size()) + L" online";
                    if (totalGpus > 0) msg += L" · " + std::to_wstring(totalGpus) + L" GPUs";
                    if (totalNvme > 0) msg += L" · " + std::to_wstring(totalNvme) + L" NVMe";
                    msg += L" · live 15s";
                    status.Text(winrt::hstring{ msg });
                }
                page->_RebuildPiosNodesUI();
            });
        }).detach();
    }

    namespace
    {
        std::wstring formatPiosUptime(int64_t sec)
        {
            if (sec < 60) return std::to_wstring(sec) + L"s";
            const int64_t m = sec / 60;
            if (m < 60) return std::to_wstring(m) + L"m";
            const int64_t h = m / 60;
            if (h < 24) return std::to_wstring(h) + L"h " + std::to_wstring(m % 60) + L"m";
            return std::to_wstring(h / 24) + L"d " + std::to_wstring(h % 24) + L"h";
        }

        std::wstring formatBytesGiB(int64_t bytes)
        {
            if (bytes <= 0) return L"0G";
            const double gib = static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0);
            wchar_t buf[32] = {};
            if (gib >= 10.0) swprintf_s(buf, L"%.0fG", gib);
            else swprintf_s(buf, L"%.1fG", gib);
            return buf;
        }
    }

    void TerminalPage::_RebuildPiosNodesUI()
    {
        auto listView = this->PiosNodeListView();
        if (!listView)
        {
            return;
        }
        auto lvItems = listView.Items();
        lvItems.Clear();

        if (_piosNodes.empty())
        {
            auto empty = WUX::Controls::TextBlock();
            empty.Text(L"Click Refresh to scan 192.168.0.200–210.");
            empty.FontSize(11);
            empty.Opacity(0.6);
            empty.Margin(WUX::ThicknessHelper::FromUniformLength(8));
            lvItems.Append(empty);
            return;
        }

        // Show online nodes first, then offline nodes
        std::vector<const PiosClusterHelper::PiosNodeInfo*> ordered;
        for (const auto& n : _piosNodes)
        {
            if (n.online) ordered.push_back(&n);
        }
        if (!_piosOnlineOnly)
        {
            for (const auto& n : _piosNodes)
            {
                if (!n.online) ordered.push_back(&n);
            }
        }

        auto weakThis = get_weak();
        for (const auto* np : ordered)
        {
            const PiosClusterHelper::PiosNodeInfo node = *np;
            if (!node.online)
            {
                auto offRow = WUX::Controls::Grid();
                offRow.Padding(WUX::ThicknessHelper::FromLengths(8, 3, 6, 3));
                offRow.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(4));
                offRow.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(8, 255, 255, 255) });

                WUX::Controls::ColumnDefinition cDot, cIp, cState;
                cDot.Width(WUX::GridLengthHelper::Auto());
                cIp.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
                cState.Width(WUX::GridLengthHelper::Auto());
                offRow.ColumnDefinitions().Append(cDot);
                offRow.ColumnDefinitions().Append(cIp);
                offRow.ColumnDefinitions().Append(cState);

                auto dot = WUX::Controls::TextBlock();
                dot.Text(L"\u25CB");
                dot.FontSize(10);
                dot.Opacity(0.4);
                dot.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 6, 0));
                WUX::Controls::Grid::SetColumn(dot, 0);
                offRow.Children().Append(dot);

                auto ipTxt = WUX::Controls::TextBlock();
                ipTxt.Text(winrt::hstring{ node.ip });
                ipTxt.FontSize(11);
                ipTxt.Opacity(0.48);
                WUX::Controls::Grid::SetColumn(ipTxt, 1);
                offRow.Children().Append(ipTxt);

                auto stTxt = WUX::Controls::TextBlock();
                stTxt.Text(L"Offline");
                stTxt.FontSize(10);
                stTxt.Opacity(0.4);
                WUX::Controls::Grid::SetColumn(stTxt, 2);
                offRow.Children().Append(stTxt);

                lvItems.Append(offRow);
                continue;
            }

            // Online node card
            const auto green = Windows::UI::ColorHelper::FromArgb(255, 34, 197, 94);
            auto card = WUX::Controls::Grid();
            card.Padding(WUX::ThicknessHelper::FromLengths(6, 5, 4, 5));
            card.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(4));
            card.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(22, 34, 197, 94) });

            WUX::Controls::ColumnDefinition cBar, cBody;
            cBar.Width(WUX::GridLengthHelper::Auto());
            cBody.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
            card.ColumnDefinitions().Append(cBar);
            card.ColumnDefinitions().Append(cBody);

            auto bar = WUX::Controls::Border();
            bar.Width(3);
            bar.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(1.5));
            bar.Margin(WUX::ThicknessHelper::FromLengths(0, 1, 6, 1));
            bar.Background(WUX::Media::SolidColorBrush{ green });
            WUX::Controls::Grid::SetColumn(bar, 0);
            card.Children().Append(bar);

            auto body = WUX::Controls::StackPanel();
            body.Spacing(3);
            WUX::Controls::Grid::SetColumn(body, 1);

            // Line 1: IP + version + action icons
            auto line1 = WUX::Controls::Grid();
            WUX::Controls::ColumnDefinition l1Ip, l1Btns;
            l1Ip.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
            l1Btns.Width(WUX::GridLengthHelper::Auto());
            line1.ColumnDefinitions().Append(l1Ip);
            line1.ColumnDefinitions().Append(l1Btns);

            auto ipStack = WUX::Controls::StackPanel();
            ipStack.Orientation(WUX::Controls::Orientation::Horizontal);
            ipStack.Spacing(5);
            ipStack.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(1, 0, 0, 0) });

            auto ipText = WUX::Controls::TextBlock();
            ipText.Text(winrt::hstring{ node.ip });
            ipText.FontSize(11.5);
            ipText.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
            ipText.VerticalAlignment(WUX::VerticalAlignment::Center);
            ipStack.Children().Append(ipText);

            if (!node.version.empty())
            {
                auto verText = WUX::Controls::TextBlock();
                verText.Text(winrt::hstring{ node.version });
                verText.FontSize(9.5);
                verText.Opacity(0.65);
                verText.VerticalAlignment(WUX::VerticalAlignment::Center);
                ipStack.Children().Append(verText);
            }
            ipStack.Tapped([weakThis, node](auto&&, auto&&) {
                if (auto p = weakThis.get()) p->_ShowPiosNodeInspectorOverlay(node);
            });
            WUX::Controls::Grid::SetColumn(ipStack, 0);
            line1.Children().Append(ipStack);

            auto btns = WUX::Controls::StackPanel();
            btns.Orientation(WUX::Controls::Orientation::Horizontal);
            btns.Spacing(2);

            auto termBtn = makeCompactGhBtn(L"\xE756", L"PIOS Terminal (/api/terminal?cmd=...)", Windows::UI::ColorHelper::FromArgb(255, 16, 185, 129));
            termBtn.Click([weakThis, ip = node.ip](auto&&, auto&&) {
                if (auto p = weakThis.get()) p->_ShowPiosTerminalOverlay(ip);
            });
            btns.Children().Append(termBtn);

            auto inspectBtn = makeCompactGhBtn(L"\xE721", L"Inspect & Discover API", Windows::UI::ColorHelper::FromArgb(255, 56, 189, 248));
            inspectBtn.Click([weakThis, node](auto&&, auto&&) {
                if (auto p = weakThis.get()) p->_ShowPiosNodeInspectorOverlay(node);
            });
            btns.Children().Append(inspectBtn);

            const std::wstring dashUrl = L"http://" + node.ip + L"/";
            auto webBtn = makeCompactGhBtn(L"\xE774", L"Open Dashboard in Web Tab", Windows::UI::ColorHelper::FromArgb(255, 168, 85, 247));
            webBtn.Click([weakThis, dashUrl, ip = node.ip](auto&&, auto&&) {
                if (auto p = weakThis.get()) p->_CreateWebViewTab(winrt::hstring{ dashUrl }, winrt::hstring{ L"PIOS " + ip });
            });
            btns.Children().Append(webBtn);

            auto extBtn = makeCompactGhBtn(L"\xE8A7", L"Open Dashboard in Browser", Windows::UI::ColorHelper::FromArgb(255, 148, 163, 184));
            extBtn.Click([weakThis, dashUrl](auto&&, auto&&) {
                if (auto p = weakThis.get()) p->_OpenExternalBrowser(dashUrl);
            });
            btns.Children().Append(extBtn);

            WUX::Controls::Grid::SetColumn(btns, 1);
            line1.Children().Append(btns);
            body.Children().Append(line1);

            // Line 2: Hardware pills (GPUs, NVMe, V3D, RAM, WALFS, uptime)
            auto pills = WUX::Controls::StackPanel();
            pills.Orientation(WUX::Controls::Orientation::Horizontal);
            pills.Spacing(4);

            auto addPill = [&pills](const std::wstring& text, Windows::UI::Color tint) {
                auto b = WUX::Controls::Border();
                b.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(3));
                b.Padding(WUX::ThicknessHelper::FromLengths(4, 0, 4, 1));
                b.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(58, tint.R, tint.G, tint.B) });
                auto tb = WUX::Controls::TextBlock();
                tb.Text(winrt::hstring{ text });
                tb.FontSize(9.5);
                tb.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
                b.Child(tb);
                pills.Children().Append(b);
            };

            if (!node.gpus.empty())
            {
                std::wstring gpuLabel = std::to_wstring(node.gpus.size()) + L"\x00D7 GPU";
                addPill(gpuLabel, Windows::UI::ColorHelper::FromArgb(255, 168, 85, 247));
            }
            else if (node.v3dSeen)
            {
                addPill(L"V3D", Windows::UI::ColorHelper::FromArgb(255, 56, 189, 248));
            }

            if (node.hasNvme)
            {
                addPill(L"NVMe", Windows::UI::ColorHelper::FromArgb(255, 245, 158, 11));
            }

            if (node.ramInstalledBytes > 0)
            {
                addPill(formatBytesGiB(node.ramInstalledBytes) + L" RAM", Windows::UI::ColorHelper::FromArgb(255, 59, 130, 246));
            }

            if (node.walfsMounted && node.walfsRegionBytes > 0)
            {
                addPill(L"WALFS " + formatBytesGiB(node.walfsRegionBytes), Windows::UI::ColorHelper::FromArgb(255, 16, 185, 129));
            }

            auto upTxt = WUX::Controls::TextBlock();
            upTxt.Text(winrt::hstring{ formatPiosUptime(node.uptimeSec) + L" · " + std::to_wstring(node.latencyMs) + L"ms" });
            upTxt.FontSize(9.5);
            upTxt.Opacity(0.62);
            upTxt.VerticalAlignment(WUX::VerticalAlignment::Center);
            pills.Children().Append(upTxt);

            pills.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(1, 0, 0, 0) });
            pills.Tapped([weakThis, node](auto&&, auto&&) {
                if (auto p = weakThis.get()) p->_ShowPiosNodeInspectorOverlay(node);
            });
            body.Children().Append(pills);
            card.Children().Append(body);

            // Context menu
            auto menu = WUX::Controls::MenuFlyout();
            auto addMi = [&menu](const wchar_t* text, const wchar_t* glyph, std::function<void()> fn) {
                auto mi = WUX::Controls::MenuFlyoutItem();
                mi.Text(text);
                WUX::Controls::FontIcon ic;
                ic.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
                ic.Glyph(glyph);
                mi.Icon(ic);
                mi.Click([fn = std::move(fn)](auto&&, auto&&) { fn(); });
                menu.Items().Append(mi);
            };
            addMi(L"PIOS Terminal (/api/terminal)...", L"\xE756", [weakThis, ip = node.ip]() {
                if (auto p = weakThis.get()) p->_ShowPiosTerminalOverlay(ip);
            });
            addMi(L"Inspect & Discover API...", L"\xE721", [weakThis, node]() {
                if (auto p = weakThis.get()) p->_ShowPiosNodeInspectorOverlay(node);
            });
            addMi(L"Open Dashboard (Web Tab)", L"\xE774", [weakThis, dashUrl, ip = node.ip]() {
                if (auto p = weakThis.get()) p->_CreateWebViewTab(winrt::hstring{ dashUrl }, winrt::hstring{ L"PIOS " + ip });
            });
            addMi(L"Open /dashboard (Web Tab)", L"\xE774", [weakThis, ip = node.ip]() {
                if (auto p = weakThis.get()) p->_CreateWebViewTab(winrt::hstring{ L"http://" + ip + L"/dashboard" }, winrt::hstring{ L"PIOS /dashboard " + ip });
            });
            addMi(L"Open Dashboard (External Browser)", L"\xE8A7", [weakThis, dashUrl]() {
                if (auto p = weakThis.get()) p->_OpenExternalBrowser(dashUrl);
            });
            addMi(L"Open /api/status (Web Tab)", L"\xE943", [weakThis, ip = node.ip]() {
                if (auto p = weakThis.get()) p->_CreateWebViewTab(winrt::hstring{ L"http://" + ip + L"/api/status" }, winrt::hstring{ L"Status " + ip });
            });
            addMi(L"Open /picoscript (Web Tab)", L"\xE943", [weakThis, ip = node.ip]() {
                if (auto p = weakThis.get()) p->_CreateWebViewTab(winrt::hstring{ L"http://" + ip + L"/picoscript" }, winrt::hstring{ L"PicoScript " + ip });
            });
            card.ContextFlyout(menu);

            // Tooltip
            std::wstring tip = node.ip + L" (" + node.version + L")\nCPU: " +
                               std::to_wstring(node.cpuPermille / 10) + L"." + std::to_wstring(node.cpuPermille % 10) + L"% @ " +
                               std::to_wstring(node.cpuMhz) + L" MHz";
            if (!node.gpus.empty())
            {
                tip += L"\nGPUs:";
                for (const auto& g : node.gpus)
                {
                    tip += L"\n  " + g.bdf + L" " + g.model + (g.vramC >= 0 ? (L" (VRAM " + std::to_wstring(g.vramC) + L"\x00B0C)") : L"");
                }
            }
            if (node.hasNvme) tip += L"\nNVMe: " + node.nvmeSummary;
            WUX::Controls::ToolTipService::SetToolTip(card, winrt::box_value(winrt::hstring{ tip }));

            lvItems.Append(card);
        }
    }

    void TerminalPage::_ShowPiosNodeInspectorOverlay(const PiosClusterHelper::PiosNodeInfo& node)
    {
        auto weakThis = get_weak();
        const std::wstring ip = node.ip;
        const std::wstring dashUrl = L"http://" + ip + L"/";

        auto panel = WUX::Controls::StackPanel();
        panel.Spacing(8);
        panel.MinWidth(560);
        panel.MaxWidth(600);

        // Hardware summary card
        auto hwText = WUX::Controls::TextBlock();
        std::wstring hw = L"Version: " + (node.version.empty() ? L"unknown" : node.version) +
                          L"  ·  Uptime: " + formatPiosUptime(node.uptimeSec) +
                          L"  ·  Latency: " + std::to_wstring(node.latencyMs) + L"ms\n" +
                          L"CPU: " + std::to_wstring(node.cpuPermille / 10) + L"." + std::to_wstring(node.cpuPermille % 10) +
                          L"% @ " + std::to_wstring(node.cpuMhz) + L" MHz" +
                          L"  ·  RAM: " + formatBytesGiB(node.ramInstalledBytes) +
                          L"  ·  NIC: " + std::to_wstring(node.nicLinkMbps) + L" Mbps\n" +
                          L"WALFS: " + (node.walfsMounted ? (L"Mounted (" + formatBytesGiB(node.walfsRegionBytes) + L", used " + formatBytesGiB(node.walfsUsedBytes) + L")") : L"Not mounted") +
                          L"\nNVMe: " + (node.hasNvme ? node.nvmeSummary : L"None detected");
        if (node.v3dSeen)
        {
            hw += L"\nOnboard GPU: VideoCore V3D (" + std::to_wstring(node.v3dCores) + L" core, " + std::to_wstring(node.v3dSlices) + L" slices)";
        }
        if (!node.gpus.empty())
        {
            hw += L"\nDiscrete GPUs (" + std::to_wstring(node.gpus.size()) + L"):";
            for (const auto& g : node.gpus)
            {
                hw += L"\n  • " + g.bdf + L"  " + g.model + (g.mapped ? L"  [mapped]" : L"  [unmapped]");
                if (g.vramC >= 0) hw += L"  VRAM " + std::to_wstring(g.vramC) + L"\x00B0C";
                if (g.pkgC >= 0) hw += L"  PKG " + std::to_wstring(g.pkgC) + L"\x00B0C";
            }
        }
        else
        {
            hw += L"\nDiscrete GPUs: None reported";
        }
        hwText.Text(winrt::hstring{ hw });
        hwText.FontSize(11.5);
        hwText.TextWrapping(WUX::TextWrapping::Wrap);
        hwText.IsTextSelectionEnabled(true);
        panel.Children().Append(hwText);

        auto openTermBtn = WUX::Controls::Button();
        openTermBtn.Content(winrt::box_value(L"Open PIOS Terminal (>_ )"));
        openTermBtn.FontSize(11.5);
        openTermBtn.Padding(WUX::ThicknessHelper::FromLengths(10, 4, 10, 4));
        openTermBtn.Click([weakThis, ip](auto&&, auto&&) {
            if (auto p = weakThis.get()) p->_ShowPiosTerminalOverlay(ip);
        });
        panel.Children().Append(openTermBtn);

        // API Discovery section
        auto discHdr = WUX::Controls::TextBlock();
        discHdr.Text(L"API Discovery (click an endpoint to fetch):");
        discHdr.FontSize(11.5);
        discHdr.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
        discHdr.Margin(WUX::ThicknessHelper::FromLengths(0, 6, 0, 0));
        panel.Children().Append(discHdr);

        auto discPanel = WUX::Controls::StackPanel();
        discPanel.Spacing(3);
        auto discLoading = WUX::Controls::TextBlock();
        discLoading.Text(L"Probing PIOS endpoints...");
        discLoading.FontSize(11);
        discLoading.Opacity(0.7);
        discPanel.Children().Append(discLoading);
        panel.Children().Append(discPanel);

        // Interactive GET explorer
        auto reqRow = WUX::Controls::Grid();
        reqRow.ColumnSpacing(6);
        reqRow.Margin(WUX::ThicknessHelper::FromLengths(0, 6, 0, 0));
        WUX::Controls::ColumnDefinition cPath, cSend;
        cPath.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
        cSend.Width(WUX::GridLengthHelper::Auto());
        reqRow.ColumnDefinitions().Append(cPath);
        reqRow.ColumnDefinitions().Append(cSend);

        auto pathBox = WUX::Controls::TextBox();
        pathBox.Text(L"/api/status");
        pathBox.FontSize(11.5);
        WUX::Controls::Grid::SetColumn(pathBox, 0);
        reqRow.Children().Append(pathBox);

        auto sendBtn = WUX::Controls::Button();
        sendBtn.Content(winrt::box_value(L"Send GET"));
        sendBtn.FontSize(11.5);
        WUX::Controls::Grid::SetColumn(sendBtn, 1);
        reqRow.Children().Append(sendBtn);
        panel.Children().Append(reqRow);

        auto respBorder = WUX::Controls::Border();
        respBorder.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(4));
        respBorder.Padding(WUX::ThicknessHelper::FromUniformLength(8));
        respBorder.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(30, 0, 0, 0) });
        auto respScroller = WUX::Controls::ScrollViewer();
        respScroller.MaxHeight(180);
        respScroller.HorizontalScrollBarVisibility(WUX::Controls::ScrollBarVisibility::Auto);
        auto respText = WUX::Controls::TextBlock();
        respText.FontFamily(WUX::Media::FontFamily{ L"Cascadia Mono, Consolas" });
        respText.FontSize(11);
        respText.TextWrapping(WUX::TextWrapping::Wrap);
        respText.IsTextSelectionEnabled(true);
        respText.Text(winrt::hstring{ node.rawStatusJson });
        respScroller.Content(respText);
        respBorder.Child(respScroller);
        panel.Children().Append(respBorder);

        auto dispatcher = Dispatcher();
        auto fetchPath = [dispatcher, ip, pathBox, respText](const std::wstring& targetPath) {
            pathBox.Text(winrt::hstring{ targetPath });
            respText.Text(winrt::hstring{ L"GET http://" + ip + targetPath + L" ..." });
            std::thread([dispatcher, ip, targetPath, respText]() {
                const auto r = PiosClusterHelper::HttpGet(ip, 80, targetPath, 800, 2000, 64 * 1024);
                dispatcher.RunAsync(CoreDispatcherPriority::Normal, [r, respText]() {
                    if (!r.ok)
                    {
                        respText.Text(winrt::hstring{ L"Error: " + r.error });
                        return;
                    }
                    std::wstring header = L"HTTP " + std::to_wstring(r.statusCode) +
                                          L"  (" + std::to_wstring(r.bodyUtf8.size()) + L" bytes, " +
                                          std::to_wstring(r.latencyMs) + L"ms)\n\n";
                    respText.Text(winrt::hstring{ header + GitHubCliHelper::detail::Utf8ToWide(r.bodyUtf8) });
                });
            }).detach();
        };

        sendBtn.Click([pathBox, fetchPath](auto&&, auto&&) {
            fetchPath(std::wstring{ pathBox.Text() });
        });
        pathBox.KeyDown([pathBox, fetchPath](auto&&, const WUX::Input::KeyRoutedEventArgs& e) {
            if (e.Key() == Windows::System::VirtualKey::Enter)
            {
                fetchPath(std::wstring{ pathBox.Text() });
                e.Handled(true);
            }
        });

        // Probe known endpoints off UI thread
        std::thread([dispatcher, ip, discPanel, fetchPath]() {
            auto eps = PiosClusterHelper::DiscoverNodeApi(ip);
            dispatcher.RunAsync(CoreDispatcherPriority::Normal, [eps = std::move(eps), discPanel, fetchPath]() mutable {
                discPanel.Children().Clear();
                for (const auto& ep : eps)
                {
                    auto row = WUX::Controls::Grid();
                    row.Padding(WUX::ThicknessHelper::FromLengths(4, 2, 4, 2));
                    row.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(3));
                    row.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(16, 255, 255, 255) });

                    WUX::Controls::ColumnDefinition cCode, cP, cPrev;
                    cCode.Width(WUX::GridLengthHelper::Auto());
                    cP.Width(WUX::GridLengthHelper::Auto());
                    cPrev.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
                    row.ColumnDefinitions().Append(cCode);
                    row.ColumnDefinitions().Append(cP);
                    row.ColumnDefinitions().Append(cPrev);

                    Windows::UI::Color sc = Windows::UI::ColorHelper::FromArgb(255, 148, 163, 184);
                    if (ep.httpStatus == 200) sc = Windows::UI::ColorHelper::FromArgb(255, 34, 197, 94);
                    else if (ep.httpStatus == 401 || ep.httpStatus == 403) sc = Windows::UI::ColorHelper::FromArgb(255, 245, 158, 11);
                    else if (ep.httpStatus >= 500) sc = Windows::UI::ColorHelper::FromArgb(255, 239, 68, 68);

                    auto badge = WUX::Controls::Border();
                    badge.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(3));
                    badge.Padding(WUX::ThicknessHelper::FromLengths(4, 0, 4, 1));
                    badge.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 6, 0));
                    badge.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(58, sc.R, sc.G, sc.B) });
                    auto ct = WUX::Controls::TextBlock();
                    ct.Text(winrt::hstring{ ep.reachable ? std::to_wstring(ep.httpStatus) : L"ERR" });
                    ct.FontSize(9.5);
                    ct.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
                    badge.Child(ct);
                    WUX::Controls::Grid::SetColumn(badge, 0);
                    row.Children().Append(badge);

                    auto pt = WUX::Controls::TextBlock();
                    pt.Text(winrt::hstring{ ep.path });
                    pt.FontFamily(WUX::Media::FontFamily{ L"Cascadia Mono, Consolas" });
                    pt.FontSize(10.5);
                    pt.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 8, 0));
                    WUX::Controls::Grid::SetColumn(pt, 1);
                    row.Children().Append(pt);

                    auto pr = WUX::Controls::TextBlock();
                    pr.Text(winrt::hstring{ ep.preview });
                    pr.FontSize(10);
                    pr.Opacity(0.6);
                    pr.TextTrimming(WUX::TextTrimming::CharacterEllipsis);
                    pr.MaxLines(1);
                    WUX::Controls::Grid::SetColumn(pr, 2);
                    row.Children().Append(pr);

                    row.Tapped([path = ep.path, fetchPath](auto&&, auto&&) {
                        fetchPath(path);
                    });
                    discPanel.Children().Append(row);
                }
            });
        }).detach();

        _ShowModalOverlay(winrt::hstring{ L"PIOS Node: " + ip },
                          panel,
                          L"Open Dashboard (Tab)",
                          [weakThis, dashUrl, ip]() {
                              if (auto p = weakThis.get()) p->_CreateWebViewTab(winrt::hstring{ dashUrl }, winrt::hstring{ L"PIOS " + ip });
                          },
                          L"Open in Browser",
                          [weakThis, dashUrl]() {
                              if (auto p = weakThis.get()) p->_OpenExternalBrowser(dashUrl);
                          },
                          L"Close",
                          pathBox);
    }

    void TerminalPage::_ShowPiosTerminalOverlay(const std::wstring& initialIp)
    {
        auto weakThis = get_weak();
        auto dispatcher = Dispatcher();

        // Collect online node IPs (always include initialIp if provided)
        std::vector<std::wstring> onlineIps;
        for (const auto& n : _piosNodes)
        {
            if (n.online)
            {
                onlineIps.push_back(n.ip);
            }
        }
        if (!initialIp.empty() && std::find(onlineIps.begin(), onlineIps.end(), initialIp) == onlineIps.end())
        {
            onlineIps.insert(onlineIps.begin(), initialIp);
        }

        auto panel = WUX::Controls::StackPanel();
        panel.Spacing(8);
        panel.MinWidth(600);
        panel.MaxWidth(640);

        // Target node selector row
        auto targetRow = WUX::Controls::Grid();
        targetRow.ColumnSpacing(8);
        WUX::Controls::ColumnDefinition cLbl, cCombo, cHint;
        cLbl.Width(WUX::GridLengthHelper::Auto());
        cCombo.Width(WUX::GridLengthHelper::FromPixels(210));
        cHint.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
        targetRow.ColumnDefinitions().Append(cLbl);
        targetRow.ColumnDefinitions().Append(cCombo);
        targetRow.ColumnDefinitions().Append(cHint);

        auto nodeLbl = WUX::Controls::TextBlock();
        nodeLbl.Text(L"Node:");
        nodeLbl.VerticalAlignment(WUX::VerticalAlignment::Center);
        WUX::Controls::Grid::SetColumn(nodeLbl, 0);
        targetRow.Children().Append(nodeLbl);

        auto nodeCombo = WUX::Controls::ComboBox();
        nodeCombo.HorizontalAlignment(WUX::HorizontalAlignment::Stretch);
        int32_t selectedIdx = 0;
        for (size_t i = 0; i < onlineIps.size(); ++i)
        {
            nodeCombo.Items().Append(winrt::box_value(winrt::hstring{ onlineIps[i] }));
            if (!initialIp.empty() && onlineIps[i] == initialIp)
            {
                selectedIdx = gsl::narrow_cast<int32_t>(i);
            }
        }
        const int32_t allNodesIdx = gsl::narrow_cast<int32_t>(onlineIps.size());
        if (onlineIps.size() > 1)
        {
            nodeCombo.Items().Append(winrt::box_value(winrt::hstring{
                L"All Online Nodes (" + std::to_wstring(onlineIps.size()) + L")" }));
        }
        if (nodeCombo.Items().Size() > 0)
        {
            nodeCombo.SelectedIndex(selectedIdx);
        }
        WUX::Controls::Grid::SetColumn(nodeCombo, 1);
        targetRow.Children().Append(nodeCombo);

        auto endpointHint = WUX::Controls::TextBlock();
        endpointHint.Text(L"GET /api/terminal?cmd=...");
        endpointHint.FontFamily(WUX::Media::FontFamily{ L"Cascadia Mono, Consolas" });
        endpointHint.FontSize(10.5);
        endpointHint.Opacity(0.6);
        endpointHint.VerticalAlignment(WUX::VerticalAlignment::Center);
        WUX::Controls::Grid::SetColumn(endpointHint, 2);
        targetRow.Children().Append(endpointHint);
        panel.Children().Append(targetRow);

        // Transcript output area
        auto respBorder = WUX::Controls::Border();
        respBorder.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(4));
        respBorder.Padding(WUX::ThicknessHelper::FromUniformLength(8));
        respBorder.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(36, 0, 0, 0) });
        respBorder.BorderThickness(WUX::ThicknessHelper::FromUniformLength(1));
        respBorder.BorderBrush(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(36, 255, 255, 255) });

        auto respScroller = WUX::Controls::ScrollViewer();
        respScroller.Height(280);
        respScroller.HorizontalScrollBarVisibility(WUX::Controls::ScrollBarVisibility::Auto);
        respScroller.VerticalScrollBarVisibility(WUX::Controls::ScrollBarVisibility::Auto);

        auto respText = WUX::Controls::TextBlock();
        respText.FontFamily(WUX::Media::FontFamily{ L"Cascadia Mono, Consolas" });
        respText.FontSize(11);
        respText.TextWrapping(WUX::TextWrapping::Wrap);
        respText.IsTextSelectionEnabled(true);
        respScroller.Content(respText);
        respBorder.Child(respScroller);

        auto transcript = std::make_shared<std::wstring>();
        auto history = std::make_shared<std::vector<std::wstring>>();
        auto historyPos = std::make_shared<int>(-1);

        auto appendTranscript = [transcript, respText, respScroller](const std::wstring& chunk) {
            if (!transcript->empty() && transcript->back() != L'\n')
            {
                transcript->push_back(L'\n');
            }
            if (!transcript->empty())
            {
                transcript->push_back(L'\n');
            }
            transcript->append(chunk);
            if (transcript->size() > 64 * 1024)
            {
                *transcript = transcript->substr(transcript->size() - 48 * 1024);
            }
            respText.Text(winrt::hstring{ *transcript });
            respScroller.UpdateLayout();
            respScroller.ChangeView(nullptr, respScroller.ScrollableHeight(), nullptr);
        };

        auto runOnTargets = [dispatcher, appendTranscript](const std::vector<std::wstring>& targets, const std::wstring& cmd) {
            if (targets.empty() || cmd.empty())
            {
                return;
            }
            std::wstring banner;
            for (size_t i = 0; i < targets.size(); ++i)
            {
                if (i > 0) banner += L", ";
                banner += targets[i];
            }
            appendTranscript(L">>> [" + banner + L"] $ " + cmd + L" ...");

            std::thread([dispatcher, targets, cmd, appendTranscript]() {
                std::vector<std::future<std::pair<std::wstring, PiosClusterHelper::PiosHttpResult>>> futs;
                futs.reserve(targets.size());
                for (const auto& ip : targets)
                {
                    futs.push_back(std::async(std::launch::async, [ip, cmd]() {
                        return std::make_pair(ip, PiosClusterHelper::RunTerminalCommand(ip, cmd, 4000));
                    }));
                }
                std::wstring out;
                for (auto& f : futs)
                {
                    auto [ip, r] = f.get();
                    if (!out.empty()) out += L"\n";
                    if (!r.ok)
                    {
                        out += L"--- pios@" + ip + L"  [ERR: " + r.error + L"] ---";
                        continue;
                    }
                    out += L"--- pios@" + ip + L"  [HTTP " + std::to_wstring(r.statusCode) +
                           L" · " + std::to_wstring(r.latencyMs) + L"ms] ---\n";
                    std::wstring body = GitHubCliHelper::detail::Utf8ToWide(r.bodyUtf8);
                    while (!body.empty() && (body.back() == L'\r' || body.back() == L'\n'))
                    {
                        body.pop_back();
                    }
                    out += body.empty() ? L"(empty response)" : body;
                }
                dispatcher.RunAsync(CoreDispatcherPriority::Normal, [appendTranscript, out = std::move(out)]() {
                    appendTranscript(out);
                });
            }).detach();
        };

        auto getSelectedTargets = [onlineIps, nodeCombo, allNodesIdx](bool forceAll) -> std::vector<std::wstring> {
            if (forceAll || (onlineIps.size() > 1 && nodeCombo.SelectedIndex() == allNodesIdx))
            {
                return onlineIps;
            }
            const int idx = nodeCombo.SelectedIndex();
            if (idx >= 0 && static_cast<size_t>(idx) < onlineIps.size())
            {
                return { onlineIps[static_cast<size_t>(idx)] };
            }
            if (!onlineIps.empty())
            {
                return { onlineIps.front() };
            }
            return {};
        };

        auto getSelectedPrimaryIp = [onlineIps, nodeCombo]() -> std::wstring {
            const int idx = nodeCombo.SelectedIndex();
            if (idx >= 0 && static_cast<size_t>(idx) < onlineIps.size())
            {
                return onlineIps[static_cast<size_t>(idx)];
            }
            return onlineIps.empty() ? std::wstring{} : onlineIps.front();
        };

        // Quick-command buttons (2 compact rows)
        auto makeQuickRow = [&panel, getSelectedTargets, runOnTargets](std::initializer_list<const wchar_t*> cmds) {
            auto row = WUX::Controls::StackPanel();
            row.Orientation(WUX::Controls::Orientation::Horizontal);
            row.Spacing(4);
            for (const wchar_t* c : cmds)
            {
                auto b = WUX::Controls::Button();
                b.Content(winrt::box_value(c));
                b.FontFamily(WUX::Media::FontFamily{ L"Cascadia Mono, Consolas" });
                b.FontSize(10.5);
                b.Padding(WUX::ThicknessHelper::FromLengths(7, 2, 7, 2));
                b.MinHeight(22);
                std::wstring cmdStr(c);
                b.Click([cmdStr, getSelectedTargets, runOnTargets](auto&&, auto&&) {
                    runOnTargets(getSelectedTargets(false), cmdStr);
                });
                row.Children().Append(b);
            }
            panel.Children().Append(row);
        };
        makeQuickRow({ L"status", L"ps", L"services", L"nvme", L"pcie1", L"lzero" });
        makeQuickRow({ L"netstat", L"walfs verify", L"bootctrl status", L"ls /", L"nic counters", L"help" });

        // Command input row
        auto cmdRow = WUX::Controls::Grid();
        cmdRow.ColumnSpacing(6);
        WUX::Controls::ColumnDefinition cInput, cRun, cRunAll, cClear;
        cInput.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
        cRun.Width(WUX::GridLengthHelper::Auto());
        cRunAll.Width(WUX::GridLengthHelper::Auto());
        cClear.Width(WUX::GridLengthHelper::Auto());
        cmdRow.ColumnDefinitions().Append(cInput);
        cmdRow.ColumnDefinitions().Append(cRun);
        cmdRow.ColumnDefinitions().Append(cRunAll);
        cmdRow.ColumnDefinitions().Append(cClear);

        auto cmdBox = WUX::Controls::TextBox();
        cmdBox.PlaceholderText(L"Enter PIOS command (e.g. status, ps, pcie1, lzero, walfs verify)");
        cmdBox.FontFamily(WUX::Media::FontFamily{ L"Cascadia Mono, Consolas" });
        cmdBox.FontSize(11.5);
        WUX::Controls::Grid::SetColumn(cmdBox, 0);
        cmdRow.Children().Append(cmdBox);

        auto runBtn = WUX::Controls::Button();
        runBtn.Content(winrt::box_value(L"Run"));
        runBtn.FontSize(11.5);
        WUX::Controls::Grid::SetColumn(runBtn, 1);
        cmdRow.Children().Append(runBtn);

        auto runAllBtn = WUX::Controls::Button();
        runAllBtn.Content(winrt::box_value(L"Run All"));
        runAllBtn.FontSize(11.5);
        runAllBtn.IsEnabled(onlineIps.size() > 1);
        WUX::Controls::ToolTipService::SetToolTip(runAllBtn, winrt::box_value(L"Run command on all online PIOS nodes in parallel"));
        WUX::Controls::Grid::SetColumn(runAllBtn, 2);
        cmdRow.Children().Append(runAllBtn);

        auto clearBtn = WUX::Controls::Button();
        clearBtn.Content(winrt::box_value(L"Clear"));
        clearBtn.FontSize(11.5);
        WUX::Controls::Grid::SetColumn(clearBtn, 3);
        cmdRow.Children().Append(clearBtn);

        panel.Children().Append(cmdRow);
        panel.Children().Append(respBorder);

        auto submitCmd = [cmdBox, history, historyPos, getSelectedTargets, runOnTargets](bool forceAll) {
            const std::wstring cmd{ cmdBox.Text() };
            if (cmd.empty()) return;
            if (history->empty() || history->back() != cmd)
            {
                history->push_back(cmd);
            }
            *historyPos = static_cast<int>(history->size());
            cmdBox.Text(L"");
            runOnTargets(getSelectedTargets(forceAll), cmd);
        };

        runBtn.Click([submitCmd](auto&&, auto&&) { submitCmd(false); });
        runAllBtn.Click([submitCmd](auto&&, auto&&) { submitCmd(true); });
        clearBtn.Click([transcript, respText](auto&&, auto&&) {
            transcript->clear();
            respText.Text(L"");
        });
        cmdBox.KeyDown([cmdBox, history, historyPos, submitCmd](auto&&, const WUX::Input::KeyRoutedEventArgs& e) {
            if (e.Key() == Windows::System::VirtualKey::Enter)
            {
                submitCmd(false);
                e.Handled(true);
            }
            else if (e.Key() == Windows::System::VirtualKey::Up && !history->empty())
            {
                if (*historyPos < 0 || *historyPos > static_cast<int>(history->size()))
                {
                    *historyPos = static_cast<int>(history->size());
                }
                if (*historyPos > 0)
                {
                    --(*historyPos);
                    cmdBox.Text(winrt::hstring{ (*history)[static_cast<size_t>(*historyPos)] });
                    cmdBox.SelectionStart(static_cast<int32_t>(cmdBox.Text().size()));
                }
                e.Handled(true);
            }
            else if (e.Key() == Windows::System::VirtualKey::Down && !history->empty())
            {
                if (*historyPos >= 0 && *historyPos + 1 < static_cast<int>(history->size()))
                {
                    ++(*historyPos);
                    cmdBox.Text(winrt::hstring{ (*history)[static_cast<size_t>(*historyPos)] });
                    cmdBox.SelectionStart(static_cast<int32_t>(cmdBox.Text().size()));
                }
                else
                {
                    *historyPos = static_cast<int>(history->size());
                    cmdBox.Text(L"");
                }
                e.Handled(true);
            }
        });

        const std::wstring title = initialIp.empty() ? L"PIOS Cluster Terminal" : (L"PIOS Terminal: " + initialIp);
        _ShowModalOverlay(
            winrt::hstring{ title },
            panel,
            L"Open Dashboard (Tab)",
            [weakThis, getSelectedPrimaryIp]() {
                const auto ip = getSelectedPrimaryIp();
                if (auto p = weakThis.get(); p && !ip.empty())
                {
                    p->_CreateWebViewTab(winrt::hstring{ L"http://" + ip + L"/" }, winrt::hstring{ L"PIOS " + ip });
                }
            },
            L"Inspect / API",
            [weakThis, getSelectedPrimaryIp]() {
                const auto ip = getSelectedPrimaryIp();
                auto p = weakThis.get();
                if (!p || ip.empty()) return;
                for (const auto& n : p->_piosNodes)
                {
                    if (n.ip == ip)
                    {
                        p->_ShowPiosNodeInspectorOverlay(n);
                        return;
                    }
                }
                PiosClusterHelper::PiosNodeInfo stub;
                stub.ip = ip;
                p->_ShowPiosNodeInspectorOverlay(stub);
            },
            L"Close",
            cmdBox);

        if (!onlineIps.empty())
        {
            runOnTargets(getSelectedTargets(false), L"status");
        }
        else
        {
            appendTranscript(L"No online PIOS nodes detected yet. Click Refresh in the PIOS sidebar to scan 192.168.0.200–210.");
        }
    }

    // ─── Quick-Prompt Keystroke Injection Bar ───────────────────────────────
    namespace
    {
        std::filesystem::path getQuickPromptsConfigPath()
        {
            try
            {
                const auto localFolder = Windows::Storage::ApplicationData::Current().LocalFolder().Path();
                return std::filesystem::path{ std::wstring_view{ localFolder } } / L"quick-prompts.cfg";
            }
            catch (...)
            {
                wchar_t* localAppData = nullptr;
                size_t len = 0;
                if (_wdupenv_s(&localAppData, &len, L"LOCALAPPDATA") == 0 && localAppData)
                {
                    std::filesystem::path p = std::filesystem::path(localAppData) / L"TabbedTerminal" / L"quick-prompts.cfg";
                    std::free(localAppData);
                    return p;
                }
                return {};
            }
        }
    }

    void TerminalPage::_LoadQuickPrompts()
    {
        _quickPrompts.clear();
        try
        {
            const auto path = getQuickPromptsConfigPath();
            if (!path.empty() && std::filesystem::exists(path))
            {
                std::wifstream in(path);
                std::wstring line;
                while (std::getline(in, line))
                {
                    if (!line.empty() && line.back() == L'\r') line.pop_back();
                    const auto tabPos = line.find(L'\t');
                    if (tabPos == std::wstring::npos) continue;
                    const auto lbl = unescapeTemplateValue(line.substr(0, tabPos));
                    const auto txt = unescapeTemplateValue(line.substr(tabPos + 1));
                    if (!lbl.empty() && !txt.empty())
                    {
                        _quickPrompts.push_back(QuickPromptItem{ lbl, txt });
                    }
                }
            }
        }
        catch (...) {}

        if (_quickPrompts.empty())
        {
            _quickPrompts = {
                { L"Status", L"How is that progressing? give me details" },
                { L"ETA", L"How long left to completion?" },
                { L"Unblock", L"What decisions do you need made to continue?" },
                { L"Commit and cleanup", L"Please commit your work to a PR on main, update the issue with your status, then clean up the old worktree and exit" }
            };
        }
    }

    void TerminalPage::_SaveQuickPrompts() const
    {
        try
        {
            const auto path = getQuickPromptsConfigPath();
            if (path.empty()) return;
            std::error_code ec;
            std::filesystem::create_directories(path.parent_path(), ec);
            std::wofstream out(path, std::ios::trunc);
            if (!out.is_open()) return;
            for (const auto& item : _quickPrompts)
            {
                out << escapeTemplateValue(item.label) << L"\t" << escapeTemplateValue(item.text) << L"\n";
            }
        }
        catch (...) {}
    }

    void TerminalPage::_InjectQuickPrompt(const std::wstring& text)
    {
        auto control = _GetActiveControl();
        if (!control)
        {
            return;
        }
        control.SendInput(winrt::hstring{ text });

        // Send CR after a short delay so TUI agents treat it as Enter rather than inline paste
        auto timer = WUX::DispatcherTimer();
        timer.Interval(std::chrono::milliseconds(60));
        timer.Tick([timer, control](auto&&, auto&&) {
            timer.Stop();
            try
            {
                control.SendInput(L"\r");
            }
            catch (...) {}
        });
        timer.Start();

        _FocusCurrentTab(false);
    }

    void TerminalPage::_RebuildQuickPromptBar()
    {
        auto panel = this->QuickPromptButtonsPanel();
        if (!panel)
        {
            return;
        }
        panel.Children().Clear();

        auto weakThis = get_weak();
        for (size_t i = 0; i < _quickPrompts.size(); ++i)
        {
            const auto item = _quickPrompts[i];
            auto btn = WUX::Controls::Button();
            btn.Content(winrt::box_value(winrt::hstring{ item.label }));
            btn.Padding(WUX::ThicknessHelper::FromLengths(8, 3, 8, 3));
            btn.MinHeight(24);
            btn.FontSize(11);
            WUX::Controls::ToolTipService::SetToolTip(btn, winrt::box_value(winrt::hstring{ item.text }));

            btn.Click([weakThis, text = item.text](auto&&, auto&&) {
                if (auto p = weakThis.get())
                {
                    p->_InjectQuickPrompt(text);
                }
            });

            auto menu = WUX::Controls::MenuFlyout();
            auto addMi = [&menu](const wchar_t* label, const wchar_t* glyph, std::function<void()> fn) {
                auto mi = WUX::Controls::MenuFlyoutItem();
                mi.Text(label);
                WUX::Controls::FontIcon ic;
                ic.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
                ic.Glyph(glyph);
                mi.Icon(ic);
                mi.Click([fn = std::move(fn)](auto&&, auto&&) { fn(); });
                menu.Items().Append(mi);
            };
            addMi(L"Send Now", L"\xE724", [weakThis, text = item.text]() {
                if (auto p = weakThis.get()) p->_InjectQuickPrompt(text);
            });
            addMi(L"Edit...", L"\xE70F", [weakThis, i]() {
                if (auto p = weakThis.get()) p->_ShowQuickPromptEditorOverlay(i);
            });
            if (i > 0)
            {
                addMi(L"Move Left", L"\xE72B", [weakThis, i]() {
                    if (auto p = weakThis.get(); p && i < p->_quickPrompts.size())
                    {
                        std::swap(p->_quickPrompts[i], p->_quickPrompts[i - 1]);
                        p->_SaveQuickPrompts();
                        p->_RebuildQuickPromptBar();
                    }
                });
            }
            if (i + 1 < _quickPrompts.size())
            {
                addMi(L"Move Right", L"\xE72A", [weakThis, i]() {
                    if (auto p = weakThis.get(); p && i + 1 < p->_quickPrompts.size())
                    {
                        std::swap(p->_quickPrompts[i], p->_quickPrompts[i + 1]);
                        p->_SaveQuickPrompts();
                        p->_RebuildQuickPromptBar();
                    }
                });
            }
            menu.Items().Append(WUX::Controls::MenuFlyoutSeparator());
            addMi(L"Delete", L"\xE74D", [weakThis, i]() {
                if (auto p = weakThis.get(); p && i < p->_quickPrompts.size())
                {
                    p->_quickPrompts.erase(p->_quickPrompts.begin() + static_cast<ptrdiff_t>(i));
                    p->_SaveQuickPrompts();
                    p->_RebuildQuickPromptBar();
                }
            });
            addMi(L"Reset to Defaults", L"\xE72C", [weakThis]() {
                if (auto p = weakThis.get())
                {
                    p->_quickPrompts = {
                        { L"Status", L"How is that progressing? give me details" },
                        { L"ETA", L"How long left to completion?" },
                        { L"Unblock", L"What decisions do you need made to continue?" },
                        { L"Commit and cleanup", L"Please commit your work to a PR on main, update the issue with your status, then clean up the old worktree and exit" }
                    };
                    p->_SaveQuickPrompts();
                    p->_RebuildQuickPromptBar();
                }
            });

            btn.ContextFlyout(menu);
            panel.Children().Append(btn);
        }
    }

    void TerminalPage::_OnAddQuickPromptClick(const IInspectable& /*sender*/, const WUX::RoutedEventArgs& /*eventArgs*/)
    {
        _ShowQuickPromptEditorOverlay(std::nullopt);
    }

    void TerminalPage::_OnTerminateCleanupClick(const IInspectable& /*sender*/, const WUX::RoutedEventArgs& /*eventArgs*/)
    {
        if (auto tab = _GetFocusedTabImpl())
        {
            _ShowTerminateAndCleanupOverlay(std::move(tab));
        }
    }

    void TerminalPage::_ShowTerminateAndCleanupOverlay(winrt::com_ptr<Tab> tab)
    {
        if (!tab)
        {
            return;
        }

        const std::wstring tabTitle{ tab->GetTabText() };
        const std::wstring folder = !tab->GetWorkingFolderOverride().empty()
                                        ? std::wstring{ tab->GetWorkingFolderOverride() }
                                        : (!tab->GetLiveWorkingFolder().empty()
                                               ? std::wstring{ tab->GetLiveWorkingFolder() }
                                               : std::wstring{ tab->GetEffectiveWorkingFolder() });
        const auto wt = AgentSessionEnumerator::ResolveGitWorktreeTarget(folder);

        auto panel = WUX::Controls::StackPanel();
        panel.Spacing(8);
        panel.MinWidth(460);

        auto header = WUX::Controls::TextBlock();
        header.Text(winrt::hstring{
            L"Terminate \"" + tabTitle + L"\"?\n"
            L"• Kills the agent/shell process and closes this tab\n"
            L"• Deregisters it from managed-agent auto-restore (will not restart)" });
        header.TextWrapping(WUX::TextWrapping::Wrap);
        panel.Children().Append(header);

        WUX::Controls::CheckBox deleteWtCheck{ nullptr };
        if (wt.isWorktree)
        {
            deleteWtCheck = WUX::Controls::CheckBox();
            deleteWtCheck.Content(winrt::box_value(winrt::hstring{
                L"Delete & deregister git worktree: " + wt.worktreeRoot }));
            deleteWtCheck.IsChecked(true);
            panel.Children().Append(deleteWtCheck);

            auto hint = WUX::Controls::TextBlock();
            hint.FontSize(11);
            hint.Opacity(0.75);
            hint.TextWrapping(WUX::TextWrapping::Wrap);
            hint.Text(winrt::hstring{
                L"Main repo: " + wt.mainRepoRoot +
                (wt.branch.empty() ? L"" : (L"  •  Branch: " + wt.branch)) });
            panel.Children().Append(hint);
        }
        else
        {
            auto hint = WUX::Controls::TextBlock();
            hint.FontSize(11);
            hint.Opacity(0.75);
            hint.TextWrapping(WUX::TextWrapping::Wrap);
            hint.Text(winrt::hstring{
                L"Not a linked git worktree (" + (folder.empty() ? L"no folder" : folder) +
                L") — will terminate and deregister the tab without deleting any repository folder." });
            panel.Children().Append(hint);
        }

        auto weakThis = get_weak();
        auto weakTab = tab->get_weak();
        auto onConfirm = [weakThis, weakTab, folder, wt, deleteWtCheck]() {
            auto p = weakThis.get();
            if (!p)
            {
                return;
            }
            const bool wantDeleteWt = wt.isWorktree && deleteWtCheck && deleteWtCheck.IsChecked() && deleteWtCheck.IsChecked().Value();

            std::wstring boundSessionId;
            if (auto t = weakTab.get())
            {
                boundSessionId = t->GetBoundSessionId();
                t->SetManagedAgent(false);
                t->SetBoundAgentSession({}, {}, false);
            }

            const std::wstring sessionLow = AgentSessionEnumerator::detail::ToLowerW(boundSessionId);
            const std::wstring folderLow = AgentSessionEnumerator::detail::ToLowerW(AgentSessionEnumerator::detail::CleanPath(folder));
            const std::wstring wtLow = AgentSessionEnumerator::detail::ToLowerW(AgentSessionEnumerator::detail::CleanPath(wt.worktreeRoot));
            auto& restores = p->_pendingManagedRestores;
            restores.erase(
                std::remove_if(restores.begin(), restores.end(), [&](const ManagedAgentRecord& rec) {
                    if (!sessionLow.empty() && !rec.sessionId.empty() &&
                        AgentSessionEnumerator::detail::ToLowerW(rec.sessionId) == sessionLow)
                    {
                        return true;
                    }
                    const std::wstring recPathLow = AgentSessionEnumerator::detail::ToLowerW(
                        AgentSessionEnumerator::detail::CleanPath(rec.worktreePath));
                    if (!recPathLow.empty() && ((!folderLow.empty() && recPathLow == folderLow) ||
                                                (!wtLow.empty() && recPathLow == wtLow)))
                    {
                        return true;
                    }
                    return false;
                }),
                restores.end());
            p->_SaveManagedAgentsManifest();

            if (auto t = weakTab.get())
            {
                t->Close();
            }
            p->_SaveManagedAgentsManifest();

            if (wantDeleteWt)
            {
                auto dispatcher = p->Dispatcher();
                std::thread([weakThis, dispatcher, wt]() {
                    std::wstring msg;
                    const bool ok = AgentSessionEnumerator::RemoveAndPruneGitWorktree(wt, msg);
                    dispatcher.RunAsync(CoreDispatcherPriority::Normal, [weakThis, ok, msg]() {
                        auto p2 = weakThis.get();
                        if (!p2)
                        {
                            return;
                        }
                        if (!ok)
                        {
                            auto errPanel = WUX::Controls::StackPanel();
                            errPanel.Spacing(8);
                            errPanel.MinWidth(440);
                            auto tb = WUX::Controls::TextBlock();
                            tb.Text(winrt::hstring{ msg });
                            tb.TextWrapping(WUX::TextWrapping::Wrap);
                            errPanel.Children().Append(tb);
                            p2->_ShowModalOverlay(L"Worktree Cleanup Incomplete",
                                                  errPanel,
                                                  L"OK",
                                                  nullptr,
                                                  L"",
                                                  nullptr,
                                                  L"",
                                                  nullptr);
                        }
                        else
                        {
                            p2->_PollLiveTelemetry();
                        }
                    });
                }).detach();
            }
        };

        _ShowModalOverlay(L"Terminate Agent & Cleanup",
                          panel,
                          L"Terminate & Cleanup",
                          onConfirm,
                          L"",
                          nullptr,
                          L"Cancel",
                          nullptr);
    }

    void TerminalPage::_ShowQuickPromptEditorOverlay(std::optional<size_t> editIndex)
    {
        auto weakThis = get_weak();
        Dispatcher().RunAsync(CoreDispatcherPriority::Normal, [weakThis, editIndex]() {
            auto page = weakThis.get();
            if (!page) return;

            std::wstring initLabel;
            std::wstring initText;
            if (editIndex && *editIndex < page->_quickPrompts.size())
            {
                initLabel = page->_quickPrompts[*editIndex].label;
                initText = page->_quickPrompts[*editIndex].text;
            }

            auto panel = WUX::Controls::StackPanel();
            panel.Spacing(8);
            panel.MinWidth(480);

            auto lLbl = WUX::Controls::TextBlock();
            lLbl.Text(L"Button Label:");
            panel.Children().Append(lLbl);

            auto labelBox = WUX::Controls::TextBox();
            labelBox.PlaceholderText(L"e.g. Run Tests");
            labelBox.Text(winrt::hstring{ initLabel });
            panel.Children().Append(labelBox);

            auto tLbl = WUX::Controls::TextBlock();
            tLbl.Text(L"Prompt Text (sent to active agent with Enter):");
            panel.Children().Append(tLbl);

            auto textBox = WUX::Controls::TextBox();
            textBox.AcceptsReturn(true);
            textBox.TextWrapping(WUX::TextWrapping::Wrap);
            textBox.MinHeight(90);
            textBox.MaxHeight(200);
            textBox.PlaceholderText(L"Enter the text to inject into the active console...");
            textBox.Text(winrt::hstring{ initText });
            panel.Children().Append(textBox);

            auto onSave = [weakThis, editIndex, labelBox, textBox]() {
                auto p = weakThis.get();
                if (!p) return;
                const std::wstring lbl{ labelBox.Text() };
                const std::wstring txt{ textBox.Text() };
                if (lbl.empty() || txt.empty()) return;

                if (editIndex && *editIndex < p->_quickPrompts.size())
                {
                    p->_quickPrompts[*editIndex] = QuickPromptItem{ lbl, txt };
                }
                else
                {
                    p->_quickPrompts.push_back(QuickPromptItem{ lbl, txt });
                }
                p->_SaveQuickPrompts();
                p->_RebuildQuickPromptBar();
            };

            page->_ShowModalOverlay(editIndex ? L"Edit Quick Prompt" : L"Add Quick Prompt",
                                    panel,
                                    L"Save",
                                    onSave,
                                    L"",
                                    nullptr,
                                    L"Cancel",
                                    labelBox);
        });
    }

    void TerminalPage::_InitGitHubSidebar()
    {
        if (!_ghRepos.empty())
        {
            return;
        }
        _initializingGitHubControls = true;
        _ghRepos = GitHubCliHelper::DetectSourceGitHubRepos(L"C:\\source");
        if (auto repoCombo = this->GitHubRepoCombo())
        {
            repoCombo.Items().Clear();
            int32_t defaultIdx = 0;
            for (size_t i = 0; i < _ghRepos.size(); ++i)
            {
                const auto& r = _ghRepos[i];
                repoCombo.Items().Append(winrt::box_value(winrt::hstring{ r.slug }));
                if (toLowerSidebar(r.slug) == toLowerSidebar(_ghSelectedRepo))
                {
                    defaultIdx = gsl::narrow_cast<int32_t>(i);
                }
            }
            if (!_ghRepos.empty())
            {
                repoCombo.SelectedIndex(defaultIdx);
                _ghSelectedRepo = _ghRepos[static_cast<size_t>(defaultIdx)].slug;
            }
        }
        if (auto stateCombo = this->GitHubStateCombo())
        {
            stateCombo.SelectedIndex(0);
            _ghSelectedState = L"open";
        }
        _initializingGitHubControls = false;
    }

    void TerminalPage::_OnGitHubRepoChanged(const IInspectable& /*sender*/, const WUX::Controls::SelectionChangedEventArgs& /*args*/)
    {
        if (_initializingGitHubControls)
        {
            return;
        }
        if (auto repoCombo = this->GitHubRepoCombo())
        {
            const int idx = repoCombo.SelectedIndex();
            if (idx >= 0 && static_cast<size_t>(idx) < _ghRepos.size())
            {
                _ghSelectedRepo = _ghRepos[static_cast<size_t>(idx)].slug;
                _RefreshGitHubTree();
            }
        }
    }

    void TerminalPage::_OnGitHubStateChanged(const IInspectable& /*sender*/, const WUX::Controls::SelectionChangedEventArgs& /*args*/)
    {
        if (_initializingGitHubControls)
        {
            return;
        }
        if (auto stateCombo = this->GitHubStateCombo())
        {
            const int idx = stateCombo.SelectedIndex();
            if (idx == 0) _ghSelectedState = L"open";
            else if (idx == 1) _ghSelectedState = L"all";
            else if (idx == 2) _ghSelectedState = L"closed";
            _RefreshGitHubTree();
        }
    }

    void TerminalPage::_OnGitHubSortChanged(const IInspectable& /*sender*/, const WUX::Controls::SelectionChangedEventArgs& /*args*/)
    {
        if (auto sortCombo = this->GitHubSortCombo())
        {
            _ghSortMode = sortCombo.SelectedIndex();
            _RebuildGitHubTreeUI();
        }
    }

    std::wstring TerminalPage::_FindSwarmLabelForIssue(int issueNumber) const
    {
        if (issueNumber <= 0) return {};
        auto fromItem = [](const GitHubCliHelper::GhItem& it) -> std::wstring {
            for (const auto& lbl : it.labels)
            {
                const auto low = toLowerSidebar(lbl.name);
                if (low.rfind(L"swarm:", 0) == 0)
                {
                    const auto sw = AgentSessionEnumerator::detail::TrimW(lbl.name.substr(6));
                    if (!sw.empty()) return sw;
                }
            }
            return {};
        };
        for (const auto& it : _ghIssues)
        {
            if (it.number == issueNumber)
            {
                if (auto sw = fromItem(it); !sw.empty()) return sw;
            }
        }
        for (const auto& it : _ghPrs)
        {
            if (it.number == issueNumber)
            {
                if (auto sw = fromItem(it); !sw.empty()) return sw;
            }
        }
        for (const auto& kv : _ghOpenCache)
        {
            if (auto it = kv.second.openIssues.find(issueNumber); it != kv.second.openIssues.end())
            {
                if (auto sw = fromItem(it->second); !sw.empty()) return sw;
            }
            if (auto it = kv.second.openPrs.find(issueNumber); it != kv.second.openPrs.end())
            {
                if (auto sw = fromItem(it->second); !sw.empty()) return sw;
            }
        }
        return {};
    }

    void TerminalPage::_OnGitHubSearchChanged(const IInspectable& /*sender*/, const WUX::Controls::TextChangedEventArgs& /*args*/)
    {
        _RebuildGitHubTreeUI();
    }

    void TerminalPage::_OnGitHubRefreshClick(const IInspectable& /*sender*/, const WUX::RoutedEventArgs& /*eventArgs*/)
    {
        _InitGitHubSidebar();
        _RefreshGitHubTree();
    }

    void TerminalPage::_OnGitHubNewIssueClick(const IInspectable& /*sender*/, const WUX::RoutedEventArgs& /*eventArgs*/)
    {
        _InitGitHubSidebar();
        _ShowGitHubNewIssueOverlay();
    }

    void TerminalPage::_RefreshGitHubTree()
    {
        _ghHasLoadedOnce = true;
        const uint64_t gen = ++_ghLoadGeneration;
        const std::wstring repo = _ghSelectedRepo.empty() ? L"WillEastbury/SmoofOS" : _ghSelectedRepo;
        const std::wstring state = _ghSelectedState.empty() ? L"open" : _ghSelectedState;

        if (auto ring = this->GitHubLoadingRing())
        {
            ring.IsActive(true);
            ring.Visibility(WUX::Visibility::Visible);
        }
        if (auto status = this->GitHubStatusText())
        {
            status.Text(winrt::hstring{ L"Loading " + repo + L" via gh..." });
        }

        auto weakThis = get_weak();
        auto dispatcher = Dispatcher();
        std::thread([weakThis, dispatcher, gen, repo, state]() {
            std::vector<GitHubCliHelper::GhItem> prs;
            std::vector<GitHubCliHelper::GhItem> issues;
            std::wstring prErr;
            std::wstring issueErr;
            const bool prOk = GitHubCliHelper::ListPullRequests(repo, state, 50, prs, prErr);
            const bool issueOk = GitHubCliHelper::ListIssues(repo, state, 50, issues, issueErr);

            dispatcher.RunAsync(CoreDispatcherPriority::Normal,
                [weakThis, gen, repo, state, prOk, issueOk, prs = std::move(prs), issues = std::move(issues), prErr = std::move(prErr), issueErr = std::move(issueErr)]() mutable {
                    auto page = weakThis.get();
                    if (!page || page->_ghLoadGeneration != gen)
                    {
                        return;
                    }
                    if (auto ring = page->GitHubLoadingRing())
                    {
                        ring.IsActive(false);
                        ring.Visibility(WUX::Visibility::Collapsed);
                    }
                    if (prOk)
                    {
                        page->_ghPrs = std::move(prs);
                    }
                    if (issueOk)
                    {
                        page->_ghIssues = std::move(issues);
                    }
                    if (state == L"open" && (prOk || issueOk))
                    {
                        auto& cache = page->_ghOpenCache[toLowerSidebar(repo)];
                        if (prOk)
                        {
                            cache.openPrs.clear();
                            for (const auto& pr : page->_ghPrs)
                            {
                                cache.openPrs[pr.number] = pr;
                            }
                        }
                        if (issueOk)
                        {
                            cache.openIssues.clear();
                            for (const auto& iss : page->_ghIssues)
                            {
                                cache.openIssues[iss.number] = iss;
                            }
                        }
                        cache.loaded = true;
                        cache.lastLoadedEpoch = static_cast<int64_t>(std::time(nullptr));
                        page->_RebuildVerticalTabSidebar();
                    }
                    if (auto status = page->GitHubStatusText())
                    {
                        if (!prOk || !issueOk)
                        {
                            const std::wstring& firstErr = !prOk ? prErr : issueErr;
                            status.Text(winrt::hstring{ L"Error: " + firstErr });
                        }
                        else
                        {
                            status.Text(winrt::hstring{
                                std::to_wstring(page->_ghPrs.size()) + L" PRs · " +
                                std::to_wstring(page->_ghIssues.size()) + L" Issues" });
                        }
                    }
                    page->_RebuildGitHubTreeUI();
                });
        }).detach();
    }

    void TerminalPage::_EnsureOpenGitHubCacheForRepo(const std::wstring& repoSlug, bool forceRefresh)
    {
        const std::wstring slug = repoSlug.empty() ? L"WillEastbury/SmoofOS" : repoSlug;
        const std::wstring key = toLowerSidebar(slug);
        auto& cache = _ghOpenCache[key];
        const int64_t now = static_cast<int64_t>(std::time(nullptr));
        if (cache.loading)
        {
            return;
        }
        if (cache.loaded && !forceRefresh && (now - cache.lastLoadedEpoch) < 120)
        {
            return;
        }
        cache.loading = true;

        auto weakThis = get_weak();
        auto dispatcher = Dispatcher();
        std::thread([weakThis, dispatcher, slug, key]() {
            std::vector<GitHubCliHelper::GhItem> prs;
            std::vector<GitHubCliHelper::GhItem> issues;
            std::wstring prErr;
            std::wstring issueErr;
            const bool prOk = GitHubCliHelper::ListPullRequests(slug, L"open", 200, prs, prErr);
            const bool issueOk = GitHubCliHelper::ListIssues(slug, L"open", 200, issues, issueErr);

            dispatcher.RunAsync(CoreDispatcherPriority::Low,
                [weakThis, key, prOk, issueOk, prs = std::move(prs), issues = std::move(issues)]() mutable {
                    auto page = weakThis.get();
                    if (!page) return;
                    auto& c = page->_ghOpenCache[key];
                    c.loading = false;
                    if (prOk)
                    {
                        c.openPrs.clear();
                        for (auto& pr : prs)
                        {
                            c.openPrs[pr.number] = std::move(pr);
                        }
                    }
                    if (issueOk)
                    {
                        c.openIssues.clear();
                        for (auto& iss : issues)
                        {
                            c.openIssues[iss.number] = std::move(iss);
                        }
                    }
                    c.loaded = (prOk || issueOk);
                    c.lastLoadedEpoch = static_cast<int64_t>(std::time(nullptr));
                    page->_RebuildVerticalTabSidebar();
                });
        }).detach();
    }

    void TerminalPage::_CollectOpenRefsForTab(const winrt::com_ptr<Tab>& tabPtr,
                                              std::vector<GitHubCliHelper::GhItem>& outOpenPrs,
                                              std::vector<GitHubCliHelper::GhItem>& outOpenIssues)
    {
        outOpenPrs.clear();
        outOpenIssues.clear();
        if (!tabPtr)
        {
            return;
        }
        const auto refs = tabPtr->GetCapturedGitHubRefs();
        if (refs.empty())
        {
            return;
        }

        const std::wstring tabRepoLow = toLowerSidebar(tabPtr->GetLiveRepoSlug());
        std::unordered_set<int> seenPr;
        std::unordered_set<int> seenIssue;
        for (const auto& r : refs)
        {
            if (!tabRepoLow.empty() && !r.isExplicitRepo && toLowerSidebar(r.repoSlug) != tabRepoLow)
            {
                continue;
            }
            const std::wstring slug = r.repoSlug.empty() ? L"WillEastbury/SmoofOS" : r.repoSlug;
            const std::wstring key = toLowerSidebar(slug);
            const auto it = _ghOpenCache.find(key);
            if (it == _ghOpenCache.end() || !it->second.loaded)
            {
                _EnsureOpenGitHubCacheForRepo(slug);
                continue;
            }
            const auto& cache = it->second;
            if (const auto prIt = cache.openPrs.find(r.number); prIt != cache.openPrs.end())
            {
                if (seenPr.insert(r.number).second)
                {
                    outOpenPrs.push_back(prIt->second);
                }
            }
            else if (const auto issIt = cache.openIssues.find(r.number); issIt != cache.openIssues.end())
            {
                if (seenIssue.insert(r.number).second)
                {
                    outOpenIssues.push_back(issIt->second);
                }
            }
        }
    }

    void TerminalPage::_RebuildGitHubTreeUI()
    {
        auto listView = this->GitHubTreeListView();
        if (!listView)
        {
            return;
        }
        auto lvItems = listView.Items();
        lvItems.Clear();

        std::wstring query;
        if (auto sb = this->GitHubSearchBox())
        {
            query = toLowerSidebar(sb.Text());
        }

        auto matchesQuery = [&query](const GitHubCliHelper::GhItem& item) {
            if (query.empty())
            {
                return true;
            }
            const std::wstring numStr = L"#" + std::to_wstring(item.number);
            if (numStr.find(query) != std::wstring::npos ||
                std::to_wstring(item.number).find(query) != std::wstring::npos ||
                toLowerSidebar(item.title).find(query) != std::wstring::npos ||
                toLowerSidebar(item.headRefName).find(query) != std::wstring::npos ||
                toLowerSidebar(item.author).find(query) != std::wstring::npos)
            {
                return true;
            }
            for (const auto& lbl : item.labels)
            {
                if (toLowerSidebar(lbl.name).find(query) != std::wstring::npos)
                {
                    return true;
                }
            }
            return false;
        };

        std::vector<const GitHubCliHelper::GhItem*> filteredPrs;
        for (const auto& pr : _ghPrs)
        {
            if (matchesQuery(pr)) filteredPrs.push_back(&pr);
        }
        std::vector<const GitHubCliHelper::GhItem*> filteredIssues;
        for (const auto& issue : _ghIssues)
        {
            if (matchesQuery(issue)) filteredIssues.push_back(&issue);
        }

        auto extractSwarm = [](const GitHubCliHelper::GhItem& it) -> std::wstring {
            for (const auto& lbl : it.labels)
            {
                const auto low = toLowerSidebar(lbl.name);
                if (low.rfind(L"swarm:", 0) == 0)
                {
                    const auto sw = AgentSessionEnumerator::detail::TrimW(lbl.name.substr(6));
                    if (!sw.empty()) return toLowerSidebar(sw);
                }
            }
            return {};
        };
        auto sortItems = [this, &extractSwarm](std::vector<const GitHubCliHelper::GhItem*>& vec) {
            std::stable_sort(vec.begin(), vec.end(), [this, &extractSwarm](const GitHubCliHelper::GhItem* a, const GitHubCliHelper::GhItem* b) {
                if (_ghSortMode == 1)
                {
                    return a->number < b->number;
                }
                if (_ghSortMode == 2)
                {
                    const auto sa = extractSwarm(*a);
                    const auto sb = extractSwarm(*b);
                    if (sa.empty() != sb.empty()) return !sa.empty();
                    if (sa != sb) return sa < sb;
                }
                return a->number > b->number;
            });
        };
        sortItems(filteredPrs);
        sortItems(filteredIssues);

        auto weakThis = get_weak();

        auto makeSectionHeader = [weakThis](const wchar_t* title,
                                            size_t count,
                                            bool expanded,
                                            Windows::UI::Color accent,
                                            const wchar_t* glyph,
                                            bool isPrSection) {
            auto hdr = WUX::Controls::Grid();
            hdr.Padding(WUX::ThicknessHelper::FromLengths(4, 4, 4, 4));
            hdr.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(4));
            hdr.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(26, 255, 255, 255) });

            WUX::Controls::ColumnDefinition cChev, cBar, cIcon, cTitle, cChat, cCount;
            cChev.Width(WUX::GridLengthHelper::Auto());
            cBar.Width(WUX::GridLengthHelper::Auto());
            cIcon.Width(WUX::GridLengthHelper::Auto());
            cTitle.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
            cChat.Width(WUX::GridLengthHelper::Auto());
            cCount.Width(WUX::GridLengthHelper::Auto());
            hdr.ColumnDefinitions().Append(cChev);
            hdr.ColumnDefinitions().Append(cBar);
            hdr.ColumnDefinitions().Append(cIcon);
            hdr.ColumnDefinitions().Append(cTitle);
            hdr.ColumnDefinitions().Append(cChat);
            hdr.ColumnDefinitions().Append(cCount);

            WUX::Controls::FontIcon chev;
            chev.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
            chev.Glyph(expanded ? L"\xE70D" : L"\xE76C");
            chev.FontSize(9.5);
            chev.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 5, 0));
            chev.VerticalAlignment(WUX::VerticalAlignment::Center);
            WUX::Controls::Grid::SetColumn(chev, 0);
            hdr.Children().Append(chev);

            auto bar = WUX::Controls::Border();
            bar.Width(3);
            bar.Height(14);
            bar.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(1.5));
            bar.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 5, 0));
            bar.Background(WUX::Media::SolidColorBrush{ accent });
            bar.VerticalAlignment(WUX::VerticalAlignment::Center);
            WUX::Controls::Grid::SetColumn(bar, 1);
            hdr.Children().Append(bar);

            WUX::Controls::FontIcon icon;
            icon.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
            icon.Glyph(glyph);
            icon.FontSize(11);
            icon.Foreground(WUX::Media::SolidColorBrush{ accent });
            icon.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 5, 0));
            icon.VerticalAlignment(WUX::VerticalAlignment::Center);
            WUX::Controls::Grid::SetColumn(icon, 2);
            hdr.Children().Append(icon);

            auto t = WUX::Controls::TextBlock();
            t.Text(title);
            t.FontSize(11.5);
            t.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
            t.VerticalAlignment(WUX::VerticalAlignment::Center);
            WUX::Controls::Grid::SetColumn(t, 3);
            hdr.Children().Append(t);

            auto chatHdrBtn = makeCompactGhBtn(L"\xE8BD",
                                               isPrSection ? L"Chat about unmerged PRs" : L"Chat about all open issues",
                                               Windows::UI::ColorHelper::FromArgb(255, 16, 163, 127));
            chatHdrBtn.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 4, 0));
            chatHdrBtn.Click([weakThis, isPrSection](auto&&, auto&&) {
                if (auto p = weakThis.get())
                {
                    if (isPrSection)
                    {
                        p->_ChatAboutUnmergedPrs();
                    }
                    else
                    {
                        p->_ChatAboutAllOpenIssues();
                    }
                }
            });
            WUX::Controls::Grid::SetColumn(chatHdrBtn, 4);
            hdr.Children().Append(chatHdrBtn);

            auto badge = WUX::Controls::Border();
            badge.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(8));
            badge.Padding(WUX::ThicknessHelper::FromLengths(6, 0, 6, 1));
            badge.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(55, accent.R, accent.G, accent.B) });
            badge.VerticalAlignment(WUX::VerticalAlignment::Center);
            auto cnt = WUX::Controls::TextBlock();
            cnt.Text(winrt::to_hstring(count));
            cnt.FontSize(10);
            cnt.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
            badge.Child(cnt);
            WUX::Controls::Grid::SetColumn(badge, 5);
            hdr.Children().Append(badge);

            auto hdrMenu = WUX::Controls::MenuFlyout();
            auto chatHdrMi = WUX::Controls::MenuFlyoutItem();
            chatHdrMi.Text(isPrSection ? L"Chat about unmerged PRs" : L"Chat about all open issues");
            WUX::Controls::FontIcon chatHdrIc;
            chatHdrIc.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
            chatHdrIc.Glyph(L"\xE8BD");
            chatHdrMi.Icon(chatHdrIc);
            chatHdrMi.Click([weakThis, isPrSection](auto&&, auto&&) {
                if (auto p = weakThis.get())
                {
                    if (isPrSection) p->_ChatAboutUnmergedPrs();
                    else p->_ChatAboutAllOpenIssues();
                }
            });
            hdrMenu.Items().Append(chatHdrMi);
            hdr.ContextFlyout(hdrMenu);

            hdr.Tapped([weakThis, isPrSection](auto&&, auto&&) {
                if (auto p = weakThis.get())
                {
                    if (isPrSection)
                    {
                        p->_ghPrsExpanded = !p->_ghPrsExpanded;
                    }
                    else
                    {
                        p->_ghIssuesExpanded = !p->_ghIssuesExpanded;
                    }
                    p->_RebuildGitHubTreeUI();
                }
            });
            return hdr;
        };

        auto makeItemRow = [weakThis](const GitHubCliHelper::GhItem& itemCopy) {
            const auto stateColor = getGhStateColor(itemCopy);
            const auto stLower = toLowerSidebar(itemCopy.state);
            const bool isOpen = (stLower == L"open");

            auto row = WUX::Controls::Grid();
            row.Padding(WUX::ThicknessHelper::FromLengths(10, 3, 2, 3));
            row.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(4));
            row.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(12, 255, 255, 255) });

            WUX::Controls::ColumnDefinition cBar, cBody;
            cBar.Width(WUX::GridLengthHelper::Auto());
            cBody.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
            row.ColumnDefinitions().Append(cBar);
            row.ColumnDefinitions().Append(cBody);

            auto accentBar = WUX::Controls::Border();
            accentBar.Width(3);
            accentBar.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(1.5));
            accentBar.Margin(WUX::ThicknessHelper::FromLengths(0, 1, 6, 1));
            accentBar.Background(WUX::Media::SolidColorBrush{ stateColor });
            WUX::Controls::Grid::SetColumn(accentBar, 0);
            row.Children().Append(accentBar);

            auto body = WUX::Controls::StackPanel();
            body.Spacing(2);
            WUX::Controls::Grid::SetColumn(body, 1);

            // Line 1 (clickable to inspect details): [#num] Title
            auto line1 = WUX::Controls::Grid();
            WUX::Controls::ColumnDefinition l1Num, l1Title;
            l1Num.Width(WUX::GridLengthHelper::Auto());
            l1Title.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
            line1.ColumnDefinitions().Append(l1Num);
            line1.ColumnDefinitions().Append(l1Title);

            auto numBadge = WUX::Controls::Border();
            numBadge.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(3));
            numBadge.Padding(WUX::ThicknessHelper::FromLengths(4, 0, 4, 1));
            numBadge.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 5, 0));
            numBadge.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(52, stateColor.R, stateColor.G, stateColor.B) });
            numBadge.VerticalAlignment(WUX::VerticalAlignment::Center);
            auto numText = WUX::Controls::TextBlock();
            numText.Text(winrt::hstring{ (itemCopy.isDraft && isOpen) ? (L"DRAFT #" + std::to_wstring(itemCopy.number)) : (L"#" + std::to_wstring(itemCopy.number)) });
            numText.FontSize(9.5);
            numText.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
            numBadge.Child(numText);
            WUX::Controls::Grid::SetColumn(numBadge, 0);
            line1.Children().Append(numBadge);

            auto titleText = WUX::Controls::TextBlock();
            titleText.Text(winrt::hstring{ itemCopy.title });
            titleText.FontSize(11.5);
            titleText.TextTrimming(WUX::TextTrimming::CharacterEllipsis);
            titleText.MaxLines(1);
            titleText.VerticalAlignment(WUX::VerticalAlignment::Center);
            WUX::Controls::Grid::SetColumn(titleText, 1);
            line1.Children().Append(titleText);

            line1.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(1, 0, 0, 0) });
            line1.Tapped([weakThis, itemCopy](auto&&, auto&&) {
                if (auto p = weakThis.get())
                {
                    p->_ShowGitHubItemDetailOverlay(itemCopy);
                }
            });
            body.Children().Append(line1);

            // Line 2: branch / labels (*) | inline action buttons (Auto)
            auto line2 = WUX::Controls::Grid();
            WUX::Controls::ColumnDefinition l2Info, l2Btns;
            l2Info.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
            l2Btns.Width(WUX::GridLengthHelper::Auto());
            line2.ColumnDefinitions().Append(l2Info);
            line2.ColumnDefinitions().Append(l2Btns);

            auto metaPanel = WUX::Controls::StackPanel();
            metaPanel.Orientation(WUX::Controls::Orientation::Horizontal);
            metaPanel.Spacing(4);
            metaPanel.VerticalAlignment(WUX::VerticalAlignment::Center);

            if (itemCopy.isPr && !itemCopy.headRefName.empty())
            {
                auto brText = WUX::Controls::TextBlock();
                brText.Text(winrt::hstring{ itemCopy.headRefName });
                brText.FontSize(10);
                brText.Opacity(0.68);
                brText.TextTrimming(WUX::TextTrimming::CharacterEllipsis);
                brText.MaxWidth(110);
                brText.VerticalAlignment(WUX::VerticalAlignment::Center);
                metaPanel.Children().Append(brText);
            }
            const size_t maxLabels = (std::min)(itemCopy.labels.size(), static_cast<size_t>(2));
            for (size_t i = 0; i < maxLabels; ++i)
            {
                const auto& lbl = itemCopy.labels[i];
                const auto lc = parseHexColorOrDefault(lbl.colorHex, Windows::UI::ColorHelper::FromArgb(255, 100, 116, 139));
                auto lb = WUX::Controls::Border();
                lb.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(3));
                lb.Padding(WUX::ThicknessHelper::FromLengths(4, 0, 4, 1));
                lb.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(56, lc.R, lc.G, lc.B) });
                auto lt = WUX::Controls::TextBlock();
                lt.Text(winrt::hstring{ lbl.name });
                lt.FontSize(9.5);
                lb.Child(lt);
                metaPanel.Children().Append(lb);
            }
            metaPanel.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(1, 0, 0, 0) });
            metaPanel.Tapped([weakThis, itemCopy](auto&&, auto&&) {
                if (auto p = weakThis.get())
                {
                    p->_ShowGitHubItemDetailOverlay(itemCopy);
                }
            });
            WUX::Controls::Grid::SetColumn(metaPanel, 0);
            line2.Children().Append(metaPanel);

            auto actions = WUX::Controls::StackPanel();
            actions.Orientation(WUX::Controls::Orientation::Horizontal);
            actions.Spacing(2);

            auto agentBtn = makeCompactGhBtn(L"\xE99A", itemCopy.isPr ? L"Spin up agent for PR" : L"Take issue with Agent", Windows::UI::ColorHelper::FromArgb(255, 56, 189, 248));
            agentBtn.Click([weakThis, itemCopy](auto&&, auto&&) {
                if (auto p = weakThis.get())
                {
                    p->_SpinUpAgentForGitHubItem(itemCopy);
                }
            });
            actions.Children().Append(agentBtn);

            auto chatBtn = makeCompactGhBtn(L"\xE8BD", itemCopy.isPr ? L"Chat about this PR" : L"Chat about this issue", Windows::UI::ColorHelper::FromArgb(255, 16, 163, 127));
            chatBtn.Click([weakThis, itemCopy](auto&&, auto&&) {
                if (auto p = weakThis.get())
                {
                    p->_ChatAboutGitHubItem(itemCopy);
                }
            });
            actions.Children().Append(chatBtn);

            if (itemCopy.isPr && isOpen)
            {
                auto mergeBtn = makeCompactGhBtn(L"\xE8F1", L"Merge PR...", Windows::UI::ColorHelper::FromArgb(255, 168, 85, 247));
                mergeBtn.Click([weakThis, itemCopy](auto&&, auto&&) {
                    if (auto p = weakThis.get())
                    {
                        p->_ShowGitHubMergeOverlay(itemCopy);
                    }
                });
                actions.Children().Append(mergeBtn);
            }

            auto editBtn = makeCompactGhBtn(L"\xE70F", L"Edit title / body", Windows::UI::ColorHelper::FromArgb(255, 250, 204, 21));
            editBtn.Click([weakThis, itemCopy](auto&&, auto&&) {
                if (auto p = weakThis.get())
                {
                    p->_ShowGitHubEditOverlay(itemCopy);
                }
            });
            actions.Children().Append(editBtn);

            auto closeBtn = makeCompactGhBtn(isOpen ? L"\xE711" : L"\xE72C",
                                             isOpen ? (itemCopy.isPr ? L"Close PR" : L"Close Issue") : (itemCopy.isPr ? L"Reopen PR" : L"Reopen Issue"),
                                             isOpen ? Windows::UI::ColorHelper::FromArgb(255, 248, 113, 113) : Windows::UI::ColorHelper::FromArgb(255, 74, 222, 128));
            closeBtn.Click([weakThis, itemCopy, isOpen](auto&&, auto&&) {
                if (auto p = weakThis.get())
                {
                    const auto repo = p->_ghSelectedRepo;
                    const bool isPr = itemCopy.isPr;
                    const int num = itemCopy.number;
                    const std::wstring verb = isOpen ? L"Closing " : L"Reopening ";
                    p->_RunGitHubActionAsync(verb + (isPr ? L"PR #" : L"Issue #") + std::to_wstring(num) + L"...",
                                             [repo, isPr, num, isOpen](std::wstring& outErr) {
                                                 return GitHubCliHelper::CloseOrReopenItem(repo, isPr, num, isOpen, L"", outErr);
                                             });
                }
            });
            actions.Children().Append(closeBtn);

            WUX::Controls::Grid::SetColumn(actions, 1);
            line2.Children().Append(actions);
            body.Children().Append(line2);
            row.Children().Append(body);

            // Rich tooltip
            std::wstring tip = (itemCopy.isPr ? L"PR #" : L"Issue #") + std::to_wstring(itemCopy.number) + L" — " + itemCopy.title +
                               L"\nState: " + itemCopy.state + (itemCopy.isDraft ? L" (Draft)" : L"");
            if (!itemCopy.author.empty()) tip += L"\nAuthor: " + itemCopy.author;
            if (!itemCopy.headRefName.empty()) tip += L"\nBranch: " + itemCopy.headRefName;
            WUX::Controls::ToolTipService::SetToolTip(row, winrt::box_value(winrt::hstring{ tip }));

            // Context menu
            auto menu = WUX::Controls::MenuFlyout();
            auto addMenu = [&menu](const wchar_t* text, const wchar_t* glyph, std::function<void()> onClick) {
                auto mi = WUX::Controls::MenuFlyoutItem();
                mi.Text(text);
                WUX::Controls::FontIcon ic;
                ic.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
                ic.Glyph(glyph);
                mi.Icon(ic);
                mi.Click([onClick = std::move(onClick)](auto&&, auto&&) { onClick(); });
                menu.Items().Append(mi);
            };

            addMenu(itemCopy.isPr ? L"Spin Up Agent for PR..." : L"Spin Up Agent for Issue...", L"\xE99A", [weakThis, itemCopy]() {
                if (auto p = weakThis.get()) p->_SpinUpAgentForGitHubItem(itemCopy);
            });
            addMenu(itemCopy.isPr ? L"Chat about this PR" : L"Chat about this issue", L"\xE8BD", [weakThis, itemCopy]() {
                if (auto p = weakThis.get()) p->_ChatAboutGitHubItem(itemCopy);
            });
            addMenu(L"Inspect Details & Comments", L"\xE8A5", [weakThis, itemCopy]() {
                if (auto p = weakThis.get()) p->_ShowGitHubItemDetailOverlay(itemCopy);
            });
            menu.Items().Append(WUX::Controls::MenuFlyoutSeparator());
            if (itemCopy.isPr && isOpen)
            {
                addMenu(L"Merge Pull Request...", L"\xE8F1", [weakThis, itemCopy]() {
                    if (auto p = weakThis.get()) p->_ShowGitHubMergeOverlay(itemCopy);
                });
                if (itemCopy.isDraft)
                {
                    addMenu(L"Mark Ready for Review", L"\xE73E", [weakThis, itemCopy]() {
                        if (auto p = weakThis.get())
                        {
                            const auto repo = p->_ghSelectedRepo;
                            const int num = itemCopy.number;
                            p->_RunGitHubActionAsync(L"Marking PR #" + std::to_wstring(num) + L" ready...",
                                                     [repo, num](std::wstring& outErr) {
                                                         return GitHubCliHelper::MarkPullRequestReady(repo, num, outErr);
                                                     });
                        }
                    });
                }
            }
            addMenu(L"Edit Title / Body...", L"\xE70F", [weakThis, itemCopy]() {
                if (auto p = weakThis.get()) p->_ShowGitHubEditOverlay(itemCopy);
            });
            addMenu(L"Add Comment...", L"\xE90A", [weakThis, itemCopy]() {
                if (auto p = weakThis.get()) p->_ShowGitHubCommentOverlay(itemCopy);
            });
            addMenu(isOpen ? (itemCopy.isPr ? L"Close PR" : L"Close Issue") : (itemCopy.isPr ? L"Reopen PR" : L"Reopen Issue"),
                    isOpen ? L"\xE711" : L"\xE72C",
                    [weakThis, itemCopy, isOpen]() {
                        if (auto p = weakThis.get())
                        {
                            const auto repo = p->_ghSelectedRepo;
                            const bool isPr = itemCopy.isPr;
                            const int num = itemCopy.number;
                            p->_RunGitHubActionAsync((isOpen ? L"Closing " : L"Reopening ") + std::wstring(isPr ? L"PR #" : L"Issue #") + std::to_wstring(num) + L"...",
                                                     [repo, isPr, num, isOpen](std::wstring& outErr) {
                                                         return GitHubCliHelper::CloseOrReopenItem(repo, isPr, num, isOpen, L"", outErr);
                                                     });
                        }
                    });
            if (!itemCopy.url.empty())
            {
                menu.Items().Append(WUX::Controls::MenuFlyoutSeparator());
                addMenu(L"Open in Default Browser", L"\xE8A7", [weakThis, itemCopy]() {
                    if (auto p = weakThis.get())
                    {
                        p->_OpenExternalBrowser(itemCopy.url);
                    }
                });
                addMenu(L"Open in Web Tab", L"\xE774", [weakThis, itemCopy]() {
                    if (auto p = weakThis.get())
                    {
                        std::wstring sw;
                        for (const auto& lbl : itemCopy.labels)
                        {
                            const auto low = toLowerSidebar(lbl.name);
                            if (low.rfind(L"swarm:", 0) == 0)
                            {
                                sw = AgentSessionEnumerator::detail::TrimW(lbl.name.substr(6));
                                if (!sw.empty()) break;
                            }
                        }
                        const std::wstring ns = std::to_wstring(itemCopy.number);
                        const std::wstring tabTitle = (itemCopy.isPr ? L"PR #" : L"Issue #") + ns;
                        const std::wstring issTag = (itemCopy.isPr ? L"PR#" : L"#") + ns;
                        p->_CreateWebViewTab(winrt::hstring{ itemCopy.url }, winrt::hstring{ tabTitle }, issTag, sw);
                    }
                });
            }
            row.ContextFlyout(menu);
            return row;
        };

        // Section 1: Pull Requests
        if (_ghSortMode == 2)
        {
            auto extractSwarmDisplay = [](const GitHubCliHelper::GhItem& it) -> std::wstring {
                for (const auto& lbl : it.labels)
                {
                    const auto low = toLowerSidebar(lbl.name);
                    if (low.rfind(L"swarm:", 0) == 0)
                    {
                        const auto sw = AgentSessionEnumerator::detail::TrimW(lbl.name.substr(6));
                        if (!sw.empty()) return sw;
                    }
                }
                return {};
            };

            struct SwarmBucket
            {
                std::wstring displayName;
                std::vector<const GitHubCliHelper::GhItem*> prs;
                std::vector<const GitHubCliHelper::GhItem*> issues;
            };
            std::map<std::wstring, SwarmBucket> buckets;
            for (const auto* pr : filteredPrs)
            {
                const std::wstring sw = extractSwarmDisplay(*pr);
                const std::wstring key = sw.empty() ? L"" : toLowerSidebar(sw);
                auto& b = buckets[key];
                if (b.displayName.empty()) b.displayName = sw.empty() ? L"No Swarm" : sw;
                b.prs.push_back(pr);
            }
            for (const auto* issue : filteredIssues)
            {
                const std::wstring sw = extractSwarmDisplay(*issue);
                const std::wstring key = sw.empty() ? L"" : toLowerSidebar(sw);
                auto& b = buckets[key];
                if (b.displayName.empty()) b.displayName = sw.empty() ? L"No Swarm" : sw;
                b.issues.push_back(issue);
            }

            if (buckets.empty())
            {
                auto empty = WUX::Controls::TextBlock();
                empty.Text(L"  No matching PRs or issues.");
                empty.FontSize(11);
                empty.Opacity(0.55);
                empty.Margin(WUX::ThicknessHelper::FromLengths(12, 4, 0, 4));
                lvItems.Append(empty);
            }
            else
            {
                std::vector<std::wstring> orderedKeys;
                orderedKeys.reserve(buckets.size());
                bool hasNoSwarm = false;
                for (const auto& kv : buckets)
                {
                    if (kv.first.empty()) hasNoSwarm = true;
                    else orderedKeys.push_back(kv.first);
                }
                if (hasNoSwarm) orderedKeys.emplace_back();

                for (const auto& key : orderedKeys)
                {
                    const auto& b = buckets[key];
                    const bool isNamed = !key.empty();
                    const Windows::UI::Color accent = isNamed
                                                          ? Windows::UI::ColorHelper::FromArgb(255, 168, 85, 247)
                                                          : Windows::UI::ColorHelper::FromArgb(255, 120, 130, 145);

                    auto hdr = WUX::Controls::Grid();
                    hdr.Padding(WUX::ThicknessHelper::FromLengths(5, 4, 5, 4));
                    hdr.Margin(WUX::ThicknessHelper::FromLengths(0, 3, 0, 1));
                    hdr.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(4));
                    hdr.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(28, accent.R, accent.G, accent.B) });

                    WUX::Controls::ColumnDefinition cBar, cIcon, cTitle, cCount;
                    cBar.Width(WUX::GridLengthHelper::Auto());
                    cIcon.Width(WUX::GridLengthHelper::Auto());
                    cTitle.Width(WUX::GridLengthHelper::FromValueAndType(1, WUX::GridUnitType::Star));
                    cCount.Width(WUX::GridLengthHelper::Auto());
                    hdr.ColumnDefinitions().Append(cBar);
                    hdr.ColumnDefinitions().Append(cIcon);
                    hdr.ColumnDefinitions().Append(cTitle);
                    hdr.ColumnDefinitions().Append(cCount);

                    auto bar = WUX::Controls::Border();
                    bar.Width(3);
                    bar.Height(14);
                    bar.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(1.5));
                    bar.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 5, 0));
                    bar.Background(WUX::Media::SolidColorBrush{ accent });
                    bar.VerticalAlignment(WUX::VerticalAlignment::Center);
                    WUX::Controls::Grid::SetColumn(bar, 0);
                    hdr.Children().Append(bar);

                    WUX::Controls::FontIcon ic;
                    ic.FontFamily(WUX::Media::FontFamily{ L"Segoe Fluent Icons, Segoe MDL2 Assets" });
                    ic.Glyph(L"\xE902");
                    ic.FontSize(11);
                    ic.Foreground(WUX::Media::SolidColorBrush{ accent });
                    ic.Margin(WUX::ThicknessHelper::FromLengths(0, 0, 5, 0));
                    ic.VerticalAlignment(WUX::VerticalAlignment::Center);
                    WUX::Controls::Grid::SetColumn(ic, 1);
                    hdr.Children().Append(ic);

                    auto title = WUX::Controls::TextBlock();
                    title.Text(winrt::hstring{ b.displayName });
                    title.FontSize(11.5);
                    title.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
                    title.TextTrimming(WUX::TextTrimming::CharacterEllipsis);
                    title.VerticalAlignment(WUX::VerticalAlignment::Center);
                    WUX::Controls::Grid::SetColumn(title, 2);
                    hdr.Children().Append(title);

                    std::wstring countStr;
                    if (!b.prs.empty()) countStr += std::to_wstring(b.prs.size()) + L" PR";
                    if (!b.issues.empty())
                    {
                        if (!countStr.empty()) countStr += L" · ";
                        countStr += std::to_wstring(b.issues.size()) + L" Iss";
                    }
                    auto badge = WUX::Controls::Border();
                    badge.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(8));
                    badge.Padding(WUX::ThicknessHelper::FromLengths(6, 0, 6, 1));
                    badge.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(52, accent.R, accent.G, accent.B) });
                    badge.VerticalAlignment(WUX::VerticalAlignment::Center);
                    auto badgeTxt = WUX::Controls::TextBlock();
                    badgeTxt.Text(winrt::hstring{ countStr });
                    badgeTxt.FontSize(9.5);
                    badgeTxt.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
                    badge.Child(badgeTxt);
                    WUX::Controls::Grid::SetColumn(badge, 3);
                    hdr.Children().Append(badge);

                    lvItems.Append(hdr);

                    for (const auto* pr : b.prs)
                    {
                        lvItems.Append(makeItemRow(*pr));
                    }
                    for (const auto* issue : b.issues)
                    {
                        lvItems.Append(makeItemRow(*issue));
                    }
                }
            }
        }
        else
        {
        lvItems.Append(makeSectionHeader(L"Pull Requests",
                                         filteredPrs.size(),
                                         _ghPrsExpanded,
                                         Windows::UI::ColorHelper::FromArgb(255, 168, 85, 247),
                                         L"\xE8F1",
                                         true));
        if (_ghPrsExpanded)
        {
            if (filteredPrs.empty())
            {
                auto empty = WUX::Controls::TextBlock();
                empty.Text(L"  No matching PRs.");
                empty.FontSize(11);
                empty.Opacity(0.55);
                empty.Margin(WUX::ThicknessHelper::FromLengths(12, 2, 0, 4));
                lvItems.Append(empty);
            }
            else
            {
                for (const auto* pr : filteredPrs)
                {
                    lvItems.Append(makeItemRow(*pr));
                }
            }
        }

        // Section 2: Issues
        lvItems.Append(makeSectionHeader(L"Issues",
                                         filteredIssues.size(),
                                         _ghIssuesExpanded,
                                         Windows::UI::ColorHelper::FromArgb(255, 34, 197, 94),
                                         L"\xE946",
                                         false));
        if (_ghIssuesExpanded)
        {
            if (filteredIssues.empty())
            {
                auto empty = WUX::Controls::TextBlock();
                empty.Text(L"  No matching issues.");
                empty.FontSize(11);
                empty.Opacity(0.55);
                empty.Margin(WUX::ThicknessHelper::FromLengths(12, 2, 0, 4));
                lvItems.Append(empty);
            }
            else
            {
                for (const auto* issue : filteredIssues)
                {
                    lvItems.Append(makeItemRow(*issue));
                }
            }
        }
        }
    }

    void TerminalPage::_RunGitHubActionAsync(const std::wstring& busyText,
                                             std::function<bool(std::wstring& outError)> work,
                                             bool refreshAfter)
    {
        if (auto ring = this->GitHubLoadingRing())
        {
            ring.IsActive(true);
            ring.Visibility(WUX::Visibility::Visible);
        }
        if (auto status = this->GitHubStatusText())
        {
            status.Text(winrt::hstring{ busyText });
        }

        auto weakThis = get_weak();
        auto dispatcher = Dispatcher();
        std::thread([weakThis, dispatcher, work = std::move(work), refreshAfter]() {
            std::wstring err;
            const bool ok = work(err);
            dispatcher.RunAsync(CoreDispatcherPriority::Normal, [weakThis, ok, err = std::move(err), refreshAfter]() {
                auto page = weakThis.get();
                if (!page)
                {
                    return;
                }
                if (auto ring = page->GitHubLoadingRing())
                {
                    ring.IsActive(false);
                    ring.Visibility(WUX::Visibility::Collapsed);
                }
                if (!ok)
                {
                    if (auto status = page->GitHubStatusText())
                    {
                        status.Text(winrt::hstring{ L"Failed: " + err });
                    }
                    auto errText = WUX::Controls::TextBlock();
                    errText.Text(winrt::hstring{ err });
                    errText.TextWrapping(WUX::TextWrapping::Wrap);
                    errText.IsTextSelectionEnabled(true);
                    errText.MaxWidth(500);
                    page->_ShowModalOverlay(L"GitHub Action Failed", errText, L"", nullptr, L"", nullptr, L"Close");
                }
                else if (refreshAfter)
                {
                    page->_RefreshGitHubTree();
                }
            });
        }).detach();
    }

    void TerminalPage::_SpinUpAgentForGitHubItem(const GitHubCliHelper::GhItem& item, std::wstring_view groupOverride)
    {
        std::wstring folderName = L"SmoofOS";
        for (const auto& r : _ghRepos)
        {
            if (toLowerSidebar(r.slug) == toLowerSidebar(_ghSelectedRepo))
            {
                folderName = r.folderName;
                break;
            }
        }

        NewAgentPrefill prefill;
        prefill.repoName = folderName;
        if (!groupOverride.empty())
        {
            prefill.groupName = std::wstring{ groupOverride };
        }
        else
        {
            for (const auto& lbl : item.labels)
            {
                const auto low = toLowerSidebar(lbl.name);
                if (low.rfind(L"swarm:", 0) == 0)
                {
                    const auto sw = AgentSessionEnumerator::detail::TrimW(lbl.name.substr(6));
                    if (!sw.empty())
                    {
                        prefill.groupName = sw;
                        break;
                    }
                }
            }
        }
        const std::wstring numStr = std::to_wstring(item.number);
        if (item.isPr)
        {
            prefill.issueNumber = L"PR#" + numStr;
            prefill.tabTitle = folderName + L" PR#" + numStr;
            prefill.initialPrompt = L"Read AGENTS.md in this repository first, then inspect GitHub PR #" + numStr +
                                    (item.headRefName.empty() ? L"" : (L" on branch " + item.headRefName)) +
                                    L" (using gh pr view " + numStr + L" and gh pr diff " + numStr +
                                    L") — \"" + item.title + L"\" — following the method and rules defined in AGENTS.md.";
        }
        else
        {
            prefill.issueNumber = L"#" + numStr;
            prefill.tabTitle = folderName + L" #" + numStr;
            prefill.initialPrompt = L"Read AGENTS.md in this repository first, then pull GitHub issue #" + numStr +
                                    L" (using gh issue view " + numStr +
                                    L") — \"" + item.title + L"\" — and work on it following the method and rules defined in AGENTS.md.";
        }
        _ShowNewAgentLauncherDialog(std::move(prefill));
    }

    void TerminalPage::_ShowGitHubItemDetailOverlay(const GitHubCliHelper::GhItem& item)
    {
        auto weakThis = get_weak();
        const auto repo = _ghSelectedRepo;
        const bool isOpen = (toLowerSidebar(item.state) == L"open");

        auto panel = WUX::Controls::StackPanel();
        panel.Spacing(10);
        panel.MinWidth(520);
        panel.MaxWidth(580);

        // Quick action strip inside modal body
        auto quickBar = WUX::Controls::StackPanel();
        quickBar.Orientation(WUX::Controls::Orientation::Horizontal);
        quickBar.Spacing(6);

        auto addQuickBtn = [&quickBar](const wchar_t* label, std::function<void()> onClick) {
            auto b = WUX::Controls::Button();
            b.Content(winrt::box_value(label));
            b.Padding(WUX::ThicknessHelper::FromLengths(8, 3, 8, 3));
            b.FontSize(11);
            b.Click([onClick = std::move(onClick)](auto&&, auto&&) { onClick(); });
            quickBar.Children().Append(b);
        };

        addQuickBtn(L"Comment...", [weakThis, item]() {
            if (auto p = weakThis.get()) p->_ShowGitHubCommentOverlay(item);
        });
        addQuickBtn(item.isPr ? L"Chat about this PR" : L"Chat about this issue", [weakThis, item]() {
            if (auto p = weakThis.get())
            {
                p->Dispatcher().RunAsync(CoreDispatcherPriority::Normal, [weakThis, item]() {
                    if (auto p2 = weakThis.get()) p2->_ChatAboutGitHubItem(item);
                });
            }
        });
        addQuickBtn(isOpen ? (item.isPr ? L"Close PR" : L"Close Issue") : (item.isPr ? L"Reopen PR" : L"Reopen Issue"),
                    [weakThis, item, isOpen, repo]() {
                        if (auto p = weakThis.get())
                        {
                            p->_CloseModalOverlay();
                            p->_RunGitHubActionAsync((isOpen ? L"Closing " : L"Reopening ") + std::wstring(item.isPr ? L"PR #" : L"Issue #") + std::to_wstring(item.number) + L"...",
                                                     [repo, isPr = item.isPr, num = item.number, isOpen](std::wstring& outErr) {
                                                         return GitHubCliHelper::CloseOrReopenItem(repo, isPr, num, isOpen, L"", outErr);
                                                     });
                        }
                    });
        if (item.isPr)
        {
            addQuickBtn(L"Spin Up Agent", [weakThis, item]() {
                if (auto p = weakThis.get()) p->_SpinUpAgentForGitHubItem(item);
            });
        }
        if (!item.url.empty())
        {
            addQuickBtn(L"Open in Browser", [weakThis, item]() {
                if (auto p = weakThis.get())
                {
                    p->_OpenExternalBrowser(item.url);
                }
            });
            addQuickBtn(L"Open Web Tab", [weakThis, item]() {
                if (auto p = weakThis.get())
                {
                    p->_CloseModalOverlay();
                    std::wstring sw;
                    for (const auto& lbl : item.labels)
                    {
                        const auto low = toLowerSidebar(lbl.name);
                        if (low.rfind(L"swarm:", 0) == 0)
                        {
                            sw = AgentSessionEnumerator::detail::TrimW(lbl.name.substr(6));
                            if (!sw.empty()) break;
                        }
                    }
                    const std::wstring ns = std::to_wstring(item.number);
                    const std::wstring tabTitle = (item.isPr ? L"PR #" : L"Issue #") + ns;
                    const std::wstring issTag = (item.isPr ? L"PR#" : L"#") + ns;
                    p->_CreateWebViewTab(winrt::hstring{ item.url }, winrt::hstring{ tabTitle }, issTag, sw);
                }
            });
        }
        panel.Children().Append(quickBar);

        if (!item.url.empty())
        {
            auto linkBtn = WUX::Controls::HyperlinkButton();
            linkBtn.Content(winrt::box_value(winrt::hstring{ item.url }));
            linkBtn.Padding(WUX::ThicknessHelper::FromUniformLength(0));
            linkBtn.FontSize(11.5);
            linkBtn.Click([weakThis, url = item.url](auto&&, auto&&) {
                if (auto p = weakThis.get())
                {
                    p->_OpenExternalBrowser(url);
                }
            });
            panel.Children().Append(linkBtn);
        }

        auto metaText = WUX::Controls::TextBlock();
        std::wstring metaLine = item.state + (item.isDraft ? L" (Draft)" : L"");
        if (!item.author.empty()) metaLine += L" · by " + item.author;
        if (!item.headRefName.empty()) metaLine += L" · branch: " + item.headRefName;
        metaText.Text(winrt::hstring{ metaLine });
        metaText.FontSize(12);
        metaText.Opacity(0.8);
        metaText.TextWrapping(WUX::TextWrapping::Wrap);
        panel.Children().Append(metaText);

        auto loadingRow = WUX::Controls::StackPanel();
        loadingRow.Orientation(WUX::Controls::Orientation::Horizontal);
        loadingRow.Spacing(8);
        auto ring = Microsoft::UI::Xaml::Controls::ProgressRing();
        ring.Width(16);
        ring.Height(16);
        ring.IsActive(true);
        auto loadingLbl = WUX::Controls::TextBlock();
        loadingLbl.Text(L"Loading details via gh...");
        loadingLbl.Opacity(0.75);
        loadingRow.Children().Append(ring);
        loadingRow.Children().Append(loadingLbl);
        panel.Children().Append(loadingRow);

        auto bodyBox = WUX::Controls::TextBlock();
        bodyBox.TextWrapping(WUX::TextWrapping::Wrap);
        bodyBox.IsTextSelectionEnabled(true);
        bodyBox.FontSize(12.5);
        bodyBox.Visibility(WUX::Visibility::Collapsed);
        panel.Children().Append(bodyBox);

        auto commentsPanel = WUX::Controls::StackPanel();
        commentsPanel.Spacing(6);
        panel.Children().Append(commentsPanel);

        const std::wstring headerTitle = (item.isPr ? L"PR #" : L"Issue #") + std::to_wstring(item.number) + L": " + item.title;
        const std::wstring primaryLabel = item.isPr ? (isOpen ? L"Merge PR..." : L"Reopen PR") : L"Spin Up Agent";
        auto dispatcher = Dispatcher();
        auto onPrimary = [weakThis, dispatcher, item, isOpen, repo]() {
            dispatcher.RunAsync(CoreDispatcherPriority::Normal, [weakThis, item, isOpen, repo]() {
                auto p = weakThis.get();
                if (!p) return;
                if (item.isPr)
                {
                    if (isOpen)
                    {
                        p->_ShowGitHubMergeOverlay(item);
                    }
                    else
                    {
                        p->_RunGitHubActionAsync(L"Reopening PR #" + std::to_wstring(item.number) + L"...",
                                                 [repo, num = item.number](std::wstring& outErr) {
                                                     return GitHubCliHelper::CloseOrReopenItem(repo, true, num, false, L"", outErr);
                                                 });
                    }
                }
                else
                {
                    p->_SpinUpAgentForGitHubItem(item);
                }
            });
        };
        auto onSecondary = [weakThis, dispatcher, item]() {
            dispatcher.RunAsync(CoreDispatcherPriority::Normal, [weakThis, item]() {
                if (auto p = weakThis.get())
                {
                    p->_ShowGitHubEditOverlay(item);
                }
            });
        };

        _ShowModalOverlay(winrt::hstring{ headerTitle },
                          panel,
                          winrt::hstring{ primaryLabel },
                          onPrimary,
                          L"Edit",
                          onSecondary,
                          L"Close");

        std::thread([dispatcher, repo, isPr = item.isPr, num = item.number, ring, loadingRow, metaText, bodyBox, commentsPanel]() {
            GitHubCliHelper::GhItemDetails details;
            std::wstring err;
            const bool ok = GitHubCliHelper::ViewItemDetails(repo, isPr, num, details, err);
            dispatcher.RunAsync(CoreDispatcherPriority::Normal,
                [ok, details = std::move(details), err = std::move(err), ring, loadingRow, metaText, bodyBox, commentsPanel]() mutable {
                    ring.IsActive(false);
                    loadingRow.Visibility(WUX::Visibility::Collapsed);
                    bodyBox.Visibility(WUX::Visibility::Visible);
                    if (!ok)
                    {
                        bodyBox.Text(winrt::hstring{ L"Failed to load details: " + err });
                        return;
                    }
                    std::wstring meta = details.state + (details.isDraft ? L" (Draft)" : L"");
                    if (!details.author.empty()) meta += L" · by " + details.author;
                    if (!details.headRefName.empty())
                    {
                        meta += L" · " + details.headRefName;
                        if (!details.baseRefName.empty()) meta += L" -> " + details.baseRefName;
                    }
                    if (!details.mergeable.empty()) meta += L" · mergeable: " + details.mergeable;
                    if (!details.reviewDecision.empty()) meta += L" · review: " + details.reviewDecision;
                    metaText.Text(winrt::hstring{ meta });

                    bodyBox.Text(winrt::hstring{ details.body.empty() ? L"(No description)" : details.body });

                    if (!details.comments.empty())
                    {
                        auto ch = WUX::Controls::TextBlock();
                        ch.Text(winrt::hstring{ L"Comments (" + std::to_wstring(details.comments.size()) + L")" });
                        ch.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
                        ch.Margin(WUX::ThicknessHelper::FromLengths(0, 8, 0, 2));
                        commentsPanel.Children().Append(ch);

                        for (const auto& c : details.comments)
                        {
                            auto card = WUX::Controls::Border();
                            card.Padding(WUX::ThicknessHelper::FromUniformLength(8));
                            card.CornerRadius(WUX::CornerRadiusHelper::FromUniformRadius(4));
                            card.Background(WUX::Media::SolidColorBrush{ Windows::UI::ColorHelper::FromArgb(24, 255, 255, 255) });
                            auto cs = WUX::Controls::StackPanel();
                            cs.Spacing(3);
                            auto ct = WUX::Controls::TextBlock();
                            ct.Text(winrt::hstring{ c.author + (c.createdAt.empty() ? L"" : (L" · " + c.createdAt)) });
                            ct.FontSize(10.5);
                            ct.Opacity(0.7);
                            auto cb = WUX::Controls::TextBlock();
                            cb.Text(winrt::hstring{ c.body });
                            cb.TextWrapping(WUX::TextWrapping::Wrap);
                            cb.IsTextSelectionEnabled(true);
                            cb.FontSize(12);
                            cs.Children().Append(ct);
                            cs.Children().Append(cb);
                            card.Child(cs);
                            commentsPanel.Children().Append(card);
                        }
                    }
                });
        }).detach();
    }

    void TerminalPage::_ShowGitHubEditOverlay(const GitHubCliHelper::GhItem& item)
    {
        auto weakThis = get_weak();
        const auto repo = _ghSelectedRepo;

        auto panel = WUX::Controls::StackPanel();
        panel.Spacing(8);
        panel.MinWidth(520);

        auto tLbl = WUX::Controls::TextBlock();
        tLbl.Text(L"Title:");
        panel.Children().Append(tLbl);

        auto titleBox = WUX::Controls::TextBox();
        titleBox.Text(winrt::hstring{ item.title });
        panel.Children().Append(titleBox);

        auto bLbl = WUX::Controls::TextBlock();
        bLbl.Text(L"Body (Markdown):");
        panel.Children().Append(bLbl);

        auto bodyBox = WUX::Controls::TextBox();
        bodyBox.AcceptsReturn(true);
        bodyBox.TextWrapping(WUX::TextWrapping::Wrap);
        bodyBox.MinHeight(180);
        bodyBox.MaxHeight(320);
        bodyBox.PlaceholderText(L"Loading current body...");
        panel.Children().Append(bodyBox);

        auto onSave = [weakThis, repo, isPr = item.isPr, num = item.number, titleBox, bodyBox]() {
            if (auto p = weakThis.get())
            {
                const std::wstring newTitle{ titleBox.Text() };
                const std::wstring newBody{ bodyBox.Text() };
                if (newTitle.empty())
                {
                    return;
                }
                p->_RunGitHubActionAsync(L"Saving " + std::wstring(isPr ? L"PR #" : L"Issue #") + std::to_wstring(num) + L"...",
                                         [repo, isPr, num, newTitle, newBody](std::wstring& outErr) {
                                             return GitHubCliHelper::EditItem(repo, isPr, num, newTitle, newBody, outErr);
                                         });
            }
        };

        const std::wstring overlayTitle = std::wstring(item.isPr ? L"Edit PR #" : L"Edit Issue #") + std::to_wstring(item.number);
        _ShowModalOverlay(winrt::hstring{ overlayTitle }, panel, L"Save", onSave, L"", nullptr, L"Cancel", titleBox);

        // Fetch existing body off the UI thread so saving never wipes it accidentally.
        auto dispatcher = Dispatcher();
        std::thread([dispatcher, repo, isPr = item.isPr, num = item.number, bodyBox]() {
            GitHubCliHelper::GhItemDetails details;
            std::wstring err;
            if (GitHubCliHelper::ViewItemDetails(repo, isPr, num, details, err))
            {
                dispatcher.RunAsync(CoreDispatcherPriority::Normal, [bodyBox, body = std::move(details.body)]() {
                    if (bodyBox.Text().empty())
                    {
                        bodyBox.Text(winrt::hstring{ body });
                    }
                    bodyBox.PlaceholderText(L"");
                });
            }
        }).detach();
    }

    void TerminalPage::_ShowGitHubCommentOverlay(const GitHubCliHelper::GhItem& item)
    {
        auto weakThis = get_weak();
        const auto repo = _ghSelectedRepo;

        auto panel = WUX::Controls::StackPanel();
        panel.Spacing(8);
        panel.MinWidth(480);

        auto lbl = WUX::Controls::TextBlock();
        lbl.Text(L"Comment (Markdown):");
        panel.Children().Append(lbl);

        auto commentBox = WUX::Controls::TextBox();
        commentBox.AcceptsReturn(true);
        commentBox.TextWrapping(WUX::TextWrapping::Wrap);
        commentBox.MinHeight(120);
        commentBox.MaxHeight(260);
        commentBox.PlaceholderText(L"Write a comment...");
        panel.Children().Append(commentBox);

        auto onPost = [weakThis, repo, isPr = item.isPr, num = item.number, commentBox]() {
            if (auto p = weakThis.get())
            {
                const std::wstring body{ commentBox.Text() };
                if (body.empty())
                {
                    return;
                }
                p->_RunGitHubActionAsync(L"Posting comment on " + std::wstring(isPr ? L"PR #" : L"Issue #") + std::to_wstring(num) + L"...",
                                         [repo, isPr, num, body](std::wstring& outErr) {
                                             return GitHubCliHelper::CommentItem(repo, isPr, num, body, outErr);
                                         },
                                         false);
            }
        };

        const std::wstring overlayTitle = std::wstring(item.isPr ? L"Comment on PR #" : L"Comment on Issue #") + std::to_wstring(item.number);
        _ShowModalOverlay(winrt::hstring{ overlayTitle }, panel, L"Post Comment", onPost, L"", nullptr, L"Cancel", commentBox);
    }

    void TerminalPage::_ShowGitHubMergeOverlay(const GitHubCliHelper::GhItem& pr)
    {
        auto weakThis = get_weak();
        const auto repo = _ghSelectedRepo;

        auto panel = WUX::Controls::StackPanel();
        panel.Spacing(10);
        panel.MinWidth(440);

        auto summary = WUX::Controls::TextBlock();
        summary.Text(winrt::hstring{ L"PR #" + std::to_wstring(pr.number) + L": " + pr.title +
                                     (pr.headRefName.empty() ? L"" : (L"\nBranch: " + pr.headRefName)) });
        summary.TextWrapping(WUX::TextWrapping::Wrap);
        panel.Children().Append(summary);

        auto mLbl = WUX::Controls::TextBlock();
        mLbl.Text(L"Merge method:");
        panel.Children().Append(mLbl);

        auto methodCombo = WUX::Controls::ComboBox();
        methodCombo.HorizontalAlignment(WUX::HorizontalAlignment::Stretch);
        methodCombo.Items().Append(winrt::box_value(L"Squash and merge"));
        methodCombo.Items().Append(winrt::box_value(L"Create a merge commit"));
        methodCombo.Items().Append(winrt::box_value(L"Rebase and merge"));
        methodCombo.SelectedIndex(0);
        panel.Children().Append(methodCombo);

        auto deleteBranchCheck = WUX::Controls::CheckBox();
        deleteBranchCheck.Content(winrt::box_value(L"Delete branch after merge"));
        deleteBranchCheck.IsChecked(false);
        panel.Children().Append(deleteBranchCheck);

        auto onMerge = [weakThis, repo, num = pr.number, methodCombo, deleteBranchCheck]() {
            if (auto p = weakThis.get())
            {
                std::wstring method = L"squash";
                if (methodCombo.SelectedIndex() == 1) method = L"merge";
                else if (methodCombo.SelectedIndex() == 2) method = L"rebase";
                const bool delBranch = deleteBranchCheck.IsChecked() && deleteBranchCheck.IsChecked().Value();
                p->_RunGitHubActionAsync(L"Merging PR #" + std::to_wstring(num) + L"...",
                                         [repo, num, method, delBranch](std::wstring& outErr) {
                                             return GitHubCliHelper::MergePullRequest(repo, num, method, delBranch, outErr);
                                         });
            }
        };

        const std::wstring overlayTitle = L"Merge PR #" + std::to_wstring(pr.number);
        _ShowModalOverlay(winrt::hstring{ overlayTitle }, panel, L"Merge", onMerge, L"", nullptr, L"Cancel", methodCombo);
    }

    void TerminalPage::_ShowGitHubNewIssueOverlay()
    {
        auto weakThis = get_weak();
        const auto repo = _ghSelectedRepo;

        auto panel = WUX::Controls::StackPanel();
        panel.Spacing(8);
        panel.MinWidth(500);

        auto tLbl = WUX::Controls::TextBlock();
        tLbl.Text(winrt::hstring{ L"New Issue in " + repo + L" — Title:" });
        panel.Children().Append(tLbl);

        auto titleBox = WUX::Controls::TextBox();
        titleBox.PlaceholderText(L"Issue title");
        panel.Children().Append(titleBox);

        auto bLbl = WUX::Controls::TextBlock();
        bLbl.Text(L"Body (Markdown):");
        panel.Children().Append(bLbl);

        auto bodyBox = WUX::Controls::TextBox();
        bodyBox.AcceptsReturn(true);
        bodyBox.TextWrapping(WUX::TextWrapping::Wrap);
        bodyBox.MinHeight(150);
        bodyBox.MaxHeight(300);
        bodyBox.PlaceholderText(L"Describe the issue...");
        panel.Children().Append(bodyBox);

        auto onCreate = [weakThis, repo, titleBox, bodyBox]() {
            if (auto p = weakThis.get())
            {
                const std::wstring title{ titleBox.Text() };
                const std::wstring body{ bodyBox.Text() };
                if (title.empty())
                {
                    return;
                }
                p->_RunGitHubActionAsync(L"Creating issue in " + repo + L"...",
                                         [repo, title, body](std::wstring& outErr) {
                                             std::wstring outUrl;
                                             return GitHubCliHelper::CreateIssue(repo, title, body, outUrl, outErr);
                                         });
            }
        };

        _ShowModalOverlay(L"New GitHub Issue", panel, L"Create Issue", onCreate, L"", nullptr, L"Cancel", titleBox);
    }

    void TerminalPage::_CreateWin32AppTab(const winrt::hstring& executable, const winrt::hstring& title, const winrt::hstring& args)
    {
        auto appContent = winrt::make<Win32AppPaneContent>(executable, title, args);
        auto pane = std::make_shared<Pane>(appContent);
        _CreateNewTabFromPane(pane);
    }
}
