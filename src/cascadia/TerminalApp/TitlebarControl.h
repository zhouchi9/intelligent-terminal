// Copyright (c) Microsoft Corporation.
// Licensed under the MIT license.

#pragma once

#include "TitlebarControl.g.h"

namespace winrt::TerminalApp::implementation
{
    struct TitlebarControl : TitlebarControlT<TitlebarControl>
    {
        TitlebarControl(uint64_t handle);

        void HoverButton(CaptionButton button);
        void PressButton(CaptionButton button);
        safe_void_coroutine ClickButton(CaptionButton button);
        void ReleaseButtons();
        float CaptionButtonWidth();

        // agentrail Task 4: adopt a chrome-owned title readout into col1.
        void HostExternalTitleText(const winrt::Windows::UI::Xaml::FrameworkElement& content);

        // agentrail sidebar-side: reflow for a right-hand rail (the readout
        // and drag bar move to the left of the hosted chrome column).
        void SetRailSide(bool railOnRight);

        // agentrail: vertical-only titlebar buttons (rail side ⇄, rail
        // collapse ◧, secondary terminal ▭). til::typed_event public
        // members double as the idl event accessors via operator().
        til::typed_event<IInspectable, IInspectable> RailSideRequested;
        til::typed_event<IInspectable, IInspectable> RailCollapseRequested;
        til::typed_event<IInspectable, IInspectable> SecondaryToggleRequested;
        // Raised when the ⇄/◧/▭ group's layout changes so the host can
        // re-punch its drag-region hole.
        til::typed_event<IInspectable, IInspectable> ChromeButtonsLayoutChanged;
        void SetVerticalChromeButtonsVisible(bool visible);
        void SetRailSideButtonGlyph(bool railOnRight);

        // agentrail: bounds of the ⇄/◧/▭ group relative to this control, in
        // DIPs. Empty when the group is collapsed. The window punches this
        // rect out of its drag region so the buttons stay XAML-interactive.
        winrt::Windows::Foundation::Rect ChromeButtonsRect();

        void RailSide_Click(const winrt::Windows::Foundation::IInspectable& sender, const winrt::Windows::UI::Xaml::RoutedEventArgs& e);
        void RailCollapse_Click(const winrt::Windows::Foundation::IInspectable& sender, const winrt::Windows::UI::Xaml::RoutedEventArgs& e);
        void SecondaryToggle_Click(const winrt::Windows::Foundation::IInspectable& sender, const winrt::Windows::UI::Xaml::RoutedEventArgs& e);

        bool Focused();
        void Focused(bool focused);

        IInspectable Content();
        void Content(IInspectable content);

        static Windows::UI::Xaml::DependencyProperty ContentDragAreaProperty();
        static Windows::UI::Xaml::FrameworkElement GetContentDragArea(const Windows::UI::Xaml::DependencyObject& target);
        static void SetContentDragArea(const Windows::UI::Xaml::DependencyObject& target, const Windows::UI::Xaml::FrameworkElement& value);

        void SetWindowVisualState(WindowVisualState visualState);
        void Root_SizeChanged(const IInspectable& sender, const Windows::UI::Xaml::SizeChangedEventArgs& e);
        void FullscreenChanged(const bool fullscreen);

        void Minimize_Click(const winrt::Windows::Foundation::IInspectable& sender, const winrt::Windows::UI::Xaml::RoutedEventArgs& e);
        void Maximize_Click(const winrt::Windows::Foundation::IInspectable& sender, const winrt::Windows::UI::Xaml::RoutedEventArgs& e);
        void Close_Click(const winrt::Windows::Foundation::IInspectable& sender, const winrt::Windows::UI::Xaml::RoutedEventArgs& e);
        void DragBar_DoubleTapped(const winrt::Windows::Foundation::IInspectable& sender, const winrt::Windows::UI::Xaml::Input::DoubleTappedRoutedEventArgs& e);

    private:
        void _OnMaximizeOrRestore(byte flag);
        HWND _window{ nullptr }; // non-owning handle; should not be freed in the dtor.

        void _backgroundChanged(winrt::Windows::UI::Xaml::Media::Brush brush);

        // agentrail Task 4: deferred adoption — the hosted chrome can still be
        // disconnected (island not loaded) when SetTitlebarContent runs, and
        // touching a disconnected XAML tree crashes; queue the content and do
        // the walk + adoption in Loaded, when the tree is live.
        winrt::Windows::UI::Xaml::FrameworkElement _pendingAdoptContent{ nullptr };
        winrt::event_token _pendingAdoptLoadedToken{};
        // agentrail Task 4: the currently adopted readout and its original
        // chrome location, so it can be restored when the chrome is un-hosted
        // (e.g. switching back to horizontal tabs).
        winrt::Windows::UI::Xaml::Controls::TextBlock _adoptedTitle{ nullptr };
        winrt::Windows::UI::Xaml::Controls::Panel _adoptedOriginalParent{ nullptr };
        uint32_t _adoptedOriginalIndex{ 0 };
        void _PendingContentLoaded(const winrt::Windows::Foundation::IInspectable& sender,
                                   const winrt::Windows::UI::Xaml::RoutedEventArgs& args);
        void _AdoptPendingTitle();
        void _RestoreAdoptedTitle();
        // agentrail sidebar-side: place the adopted readout per current side.
        void _PlaceAdoptedReadout();
        bool _railOnRight{ false };
        static winrt::Windows::UI::Xaml::Controls::TextBlock _FindTaggedTitleText(const winrt::Windows::UI::Xaml::DependencyObject& root);
    };
}

namespace winrt::TerminalApp::factory_implementation
{
    BASIC_FACTORY(TitlebarControl);
}
