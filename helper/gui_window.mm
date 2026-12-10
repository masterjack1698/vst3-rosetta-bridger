#import "gui_window.h"
#import "pluginterfaces/gui/iplugview.h"
#import "pluginterfaces/vst/ivsteditcontroller.h"
#import <AppKit/AppKit.h>
#import <dispatch/dispatch.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

using namespace Steinberg;
using namespace Steinberg::Vst;

@interface BridgeNSWindow : NSWindow
@end

@implementation BridgeNSWindow
- (BOOL)canBecomeKeyWindow {
    return YES;
}
- (BOOL)canBecomeMainWindow {
    return YES;
}
@end

@interface BridgeWindowDelegate : NSObject <NSWindowDelegate> {
@public
    void* owner;
}
@end

@interface BridgeEventObserver : NSObject
@end

namespace {

void runOnMainSync(dispatch_block_t block) {
    if ([NSThread isMainThread]) {
        block();
    } else {
        dispatch_sync(dispatch_get_main_queue(), block);
    }
}

class HelperPlugFrame : public IPlugFrame {
public:
    explicit HelperPlugFrame(NSWindow* window, IPlugView* view)
        : window_(window), view_(view), refCount_(1) {}

    void setWindowAndView(NSWindow* window, IPlugView* view) {
        window_ = window;
        view_ = view;
    }

    tresult PLUGIN_API queryInterface(const TUID _iid, void** obj) SMTG_OVERRIDE {
        QUERY_INTERFACE(_iid, obj, FUnknown::iid, FUnknown)
        QUERY_INTERFACE(_iid, obj, IPlugFrame::iid, IPlugFrame)
        *obj = nullptr;
        return kNoInterface;
    }

    uint32 PLUGIN_API addRef() SMTG_OVERRIDE {
        return ++refCount_;
    }

    uint32 PLUGIN_API release() SMTG_OVERRIDE {
        const uint32 r = --refCount_;
        if (r == 0) {
            delete this;
        }
        return r;
    }

    tresult PLUGIN_API resizeView(IPlugView* view, ViewRect* newSize) SMTG_OVERRIDE {
        if (!newSize) {
            return kInvalidArgument;
        }
        const int32 w = std::max<int32>(100, newSize->getWidth());
        const int32 h = std::max<int32>(100, newSize->getHeight());

        if (window_) {
            NSRect contentRect = NSMakeRect(0, 0, static_cast<CGFloat>(w), static_cast<CGFloat>(h));
            NSRect frameRect = [window_ frameRectForContentRect:contentRect];
            NSRect curFrame = [window_ frame];
            frameRect.origin.x = curFrame.origin.x;
            frameRect.origin.y = curFrame.origin.y + (curFrame.size.height - frameRect.size.height);
            [window_ setFrame:frameRect display:YES animate:NO];
            if ([window_ contentView]) {
                [[window_ contentView] setFrameSize:NSMakeSize(static_cast<CGFloat>(w), static_cast<CGFloat>(h))];
            }
        }

        ViewRect applied(0, 0, w, h);
        IPlugView* target = view ? view : view_;
        if (target) {
            target->onSize(&applied);
        }
        return kResultOk;
    }

private:
    __weak NSWindow* window_ = nil;
    IPlugView* view_ = nullptr;
    uint32 refCount_ = 1;
};

} // namespace

namespace bridge_gui {

struct FloatingEditorWindow::Impl {
    NSWindow* window = nil;
    BridgeWindowDelegate* winDelegate = nil;
    BridgeEventObserver* eventObserver = nil;
    IPlugView* plugView = nullptr;
    HelperPlugFrame* plugFrame = nullptr;
    bool canResize = false;
    int32_t width = 0;
    int32_t height = 0;
    bool closing = false;

    void closeInternal() {
        if (closing) {
            return;
        }
        closing = true;

        if (plugView) {
            plugView->setFrame(nullptr);
            plugView->removed();
            plugView->release();
            plugView = nullptr;
        }
        if (plugFrame) {
            plugFrame->setWindowAndView(nil, nullptr);
            plugFrame->release();
            plugFrame = nullptr;
        }
        if (window) {
            [window setDelegate:nil];
            [window orderOut:nil];
            [window close];
            window = nil;
        }
        if (eventObserver) {
            [[NSNotificationCenter defaultCenter] removeObserver:eventObserver];
            eventObserver = nil;
        }
        winDelegate = nil;
        canResize = false;
        width = 0;
        height = 0;
        closing = false;
    }
};

} // namespace bridge_gui

@implementation BridgeWindowDelegate
- (void)windowWillClose:(NSNotification*)notification {
    (void)notification;
    auto* impl = static_cast<bridge_gui::FloatingEditorWindow::Impl*>(owner);
    if (impl) {
        impl->closeInternal();
    }
}

- (BOOL)windowShouldZoom:(NSWindow*)window toFrame:(NSRect)newFrame {
    return YES;
}

- (void)windowDidBecomeKey:(NSNotification*)notification {
    NSWindow* win = [notification object];
    [win makeFirstResponder:[win contentView]];
    std::fprintf(stderr, "[gui] finestra: DID become key\n");
}

- (void)windowDidResignKey:(NSNotification*)notification {
    // Diagnostica: se la finestra perde il key status, i menu popup/chiusi
    // dal plugin possono venire chiusi dal sistema. Logghiamo per capire chi lo causa.
    std::fprintf(stderr, "[gui] finestra: DID resign key (menu possono essere chiusi!)\n");
}

- (void)windowDidBecomeMain:(NSNotification*)notification {
    std::fprintf(stderr, "[gui] finestra: DID become main\n");
}

- (void)windowDidResignMain:(NSNotification*)notification {
    std::fprintf(stderr, "[gui] finestra: DID resign main\n");
}

@end


@implementation BridgeEventObserver

- (void)onMenuDidBeginTracking:(NSNotification*)note {
    std::fprintf(stderr, "[gui] DIAGNOSTICA: NSMenu ha iniziato tracking: %s\n",
                 [[[note object] title] UTF8String] ?: "(senza titolo)");
}

- (void)onMenuDidEndTracking:(NSNotification*)note {
    std::fprintf(stderr, "[gui] DIAGNOSTICA: NSMenu ha TERMINATO tracking: %s\n",
                 [[[note object] title] UTF8String] ?: "(senza titolo)");
}

- (void)onMenuWillSendAction:(NSNotification*)note {
    NSMenuItem* item = note.userInfo[@"NSMenuItem"];
    std::fprintf(stderr, "[gui] DIAGNOSTICA: NSMenu sta per inviare action su: %s\n",
                 [item.title UTF8String] ?: "(senza titolo)");
}

- (void)onAppResignActive:(NSNotification*)note {
    std::fprintf(stderr, "[gui] DIAGNOSTICA: NSApp DID resign active (potrebbe causare chiusura menu)\n");
}

@end

namespace bridge_gui {

FloatingEditorWindow::FloatingEditorWindow() : impl_(new Impl()) {}

FloatingEditorWindow::~FloatingEditorWindow() {
    close();
    delete impl_;
    impl_ = nullptr;
}

bool FloatingEditorWindow::open(IEditController* controller,
                                  int32_t preferredWidth,
                                  int32_t preferredHeight,
                                  const std::string& title,
                                  WindowState& outState) {
    outState = WindowState {};
    if (!controller || !impl_) {
        return false;
    }

    __block bool success = false;
    __block WindowState resultState {};

    runOnMainSync(^{
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];

        impl_->closeInternal();

        IPlugView* view = controller->createView(ViewType::kEditor);
        if (!view) {
            return;
        }

        if (view->isPlatformTypeSupported(kPlatformTypeNSView) != kResultTrue) {
            view->release();
            return;
        }

        impl_->canResize = (view->canResize() == kResultTrue);

        ViewRect rect {};
        int32 w = 800;
        int32 h = 500;
        if (view->getSize(&rect) == kResultOk && rect.getWidth() > 0 && rect.getHeight() > 0) {
            w = rect.getWidth();
            h = rect.getHeight();
        } else if (preferredWidth > 0 && preferredHeight > 0) {
            w = preferredWidth;
            h = preferredHeight;
        }

        NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable;
        if (impl_->canResize) {
            style |= NSWindowStyleMaskResizable;
        }

        NSRect contentRect = NSMakeRect(0, 0, static_cast<CGFloat>(w), static_cast<CGFloat>(h));
        BridgeNSWindow* win = [[BridgeNSWindow alloc] initWithContentRect:contentRect
                                                              styleMask:style
                                                                backing:NSBackingStoreBuffered
                                                                  defer:NO];
        NSString* winTitle = title.empty()
            ? @"VST3 Editor (x86_64)"
            : [NSString stringWithUTF8String:title.c_str()];
        [win setTitle:(winTitle ? winTitle : @"VST3 Editor (x86_64)")];
        [win setReleasedWhenClosed:NO];
        [win setIgnoresMouseEvents:NO];
        // NON usare NSFloatingWindowLevel: i menu popup di AppKit (NSMenu, NSPopUpButton)
        // creano finestre di tracking a livello normale; se la finestra editor è
        // floating sopra di esse, il sistema manda l'evento mouse-up a noi e il menu
        // viene chiuso immediatamente dopo l'apertura.
        [win setLevel:NSNormalWindowLevel];
        [win center];

        BridgeWindowDelegate* del = [[BridgeWindowDelegate alloc] init];
        del->owner = impl_;
        [win setDelegate:del];

        NSView* hostView = [[NSView alloc] initWithFrame:contentRect];
        [hostView setAutoresizingMask:NSViewWidthSizable | NSViewHeightSizable];
        [win setContentView:hostView];

        HelperPlugFrame* frame = new HelperPlugFrame(win, view);
        view->setFrame(frame);

        if (view->attached((__bridge void*)hostView, kPlatformTypeNSView) != kResultOk) {
            [win setDelegate:nil];
            view->setFrame(nullptr);
            frame->release();
            view->release();
            [win close];
            return;
        }

        if (view->getSize(&rect) == kResultOk && rect.getWidth() > 0 && rect.getHeight() > 0) {
            w = rect.getWidth();
            h = rect.getHeight();
            NSRect updatedFrame = [win frameRectForContentRect:NSMakeRect(0, 0, w, h)];
            [win setFrame:updatedFrame display:NO];
            [hostView setFrame:NSMakeRect(0, 0, w, h)];
        }

        impl_->window = win;
        impl_->winDelegate = del;
        impl_->plugView = view;
        impl_->plugFrame = frame;
        impl_->width = w;
        impl_->height = h;

        // Assicura che la finestra sia key e main window
        [NSApp activateIgnoringOtherApps:YES];
        [win makeKeyAndOrderFront:nil];

        // Osservatore globale degli eventi: diagnostica su chi apre/chiude i menu.
        // Se in stderr vedi "menu chiuso" subito dopo "menu aperto", il problema è
        // a monte (plugin) e non nel nostro pump loop.
        if (!impl_->eventObserver) {
            impl_->eventObserver = [[BridgeEventObserver alloc] init];
        }
        NSNotificationCenter* nc = [NSNotificationCenter defaultCenter];
        [nc addObserver:impl_->eventObserver
               selector:@selector(onMenuDidBeginTracking:)
                   name:NSMenuDidBeginTrackingNotification
                 object:nil];
        [nc addObserver:impl_->eventObserver
               selector:@selector(onMenuDidEndTracking:)
                   name:NSMenuDidEndTrackingNotification
                 object:nil];
        [nc addObserver:impl_->eventObserver
               selector:@selector(onMenuWillSendAction:)
                   name:NSMenuWillSendActionNotification
                 object:nil];
        [nc addObserver:impl_->eventObserver
               selector:@selector(onAppResignActive:)
                   name:NSApplicationDidResignActiveNotification
                 object:nil];

        resultState.open = true;
        resultState.width = w;
        resultState.height = h;
        resultState.canResize = impl_->canResize;
        success = true;
    });

    outState = resultState;
    return success;
}

bool FloatingEditorWindow::close() {
    if (!impl_) {
        return true;
    }
    runOnMainSync(^{
        impl_->closeInternal();
    });
    return true;
}

bool FloatingEditorWindow::resize(int32_t width, int32_t height, WindowState& outState) {
    outState = WindowState {};
    if (!impl_) {
        return false;
    }

    __block bool success = false;
    __block WindowState resultState {};

    runOnMainSync(^{
        if (!impl_->window || !impl_->plugView) {
            return;
        }

        ViewRect candidate(0, 0, std::max<int32_t>(100, width), std::max<int32_t>(100, height));
        if (impl_->canResize) {
            impl_->plugView->checkSizeConstraint(&candidate);
        } else {
            candidate = ViewRect(0, 0, impl_->width, impl_->height);
        }

        const int32 w = std::max<int32_t>(100, candidate.getWidth());
        const int32 h = std::max<int32_t>(100, candidate.getHeight());

        NSRect curFrame = [impl_->window frame];
        NSRect nextFrame = [impl_->window frameRectForContentRect:NSMakeRect(0, 0, w, h)];
        nextFrame.origin.x = curFrame.origin.x;
        nextFrame.origin.y = curFrame.origin.y + (curFrame.size.height - nextFrame.size.height);

        [impl_->window setFrame:nextFrame display:YES animate:NO];
        if ([impl_->window contentView]) {
            [[impl_->window contentView] setFrameSize:NSMakeSize(w, h)];
        }

        ViewRect finalRect(0, 0, w, h);
        impl_->plugView->onSize(&finalRect);

        ViewRect queried {};
        if (impl_->plugView->getSize(&queried) == kResultOk && queried.getWidth() > 0 && queried.getHeight() > 0) {
            impl_->width = queried.getWidth();
            impl_->height = queried.getHeight();
        } else {
            impl_->width = w;
            impl_->height = h;
        }

        resultState.open = true;
        resultState.width = impl_->width;
        resultState.height = impl_->height;
        resultState.canResize = impl_->canResize;
        success = true;
    });

    outState = resultState;
    return success;
}

void pumpMainEventsOnce(double timeoutSec) {
    if (![NSThread isMainThread]) {
        return;
    }
    [NSApplication sharedApplication];
    NSDate* until = [NSDate dateWithTimeIntervalSinceNow:std::max(0.0, timeoutSec)];

    // Processa gli eventi in TUTTE le common modes (default, tracking, modal panel).
    // Il tracking mode è essenziale per i menu popup e per il mouse tracking
    // dei plugin custom-drawn (come MODO BASS) che gestiscono drag fuori dalla finestra.
    static NSArray<NSString*>* modes = nil;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        modes = @[NSDefaultRunLoopMode, NSEventTrackingRunLoopMode, NSModalPanelRunLoopMode];
    });

    while ([until compare:[NSDate date]] == NSOrderedDescending) {
        BOOL gotEvent = NO;
        for (NSString* modeName in modes) {
            NSEvent* ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                            untilDate:until
                                               inMode:modeName
                                              dequeue:YES];
            if (ev) {
                [NSApp sendEvent:ev];
                gotEvent = YES;
                break;
            }
        }
        if (!gotEvent) {
            break;
        }
    }
    [NSApp updateWindows];
}

} // namespace bridge_gui