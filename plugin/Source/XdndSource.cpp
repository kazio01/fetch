#include "XdndSource.h"

#if JUCE_LINUX
 #include <X11/Xlib.h>
 #include <X11/Xatom.h>
 #include <poll.h>
 #include <atomic>
 #include <mutex>
 #include <thread>

namespace xdnd
{
namespace
{
std::atomic<bool> running { false }, quitting { false };
std::mutex threadLock;
std::thread worker;

struct Joiner   // the drag ends within seconds; never leave the thread running while the plugin unloads
{
    ~Joiner()
    {
        quitting = true;
        const std::lock_guard<std::mutex> l (threadLock);
        if (worker.joinable())
            worker.join();
    }
} joiner;

struct Drag
{
    Display* d = nullptr;
    Window root = 0, src = 0;
    Atom aAware, aProxy, aEnter, aPosition, aStatus, aLeave, aDrop, aFinished, aSelection, aTypeList, aCopy,
         aUriList, aTextPlain, aTargets, aStamp;
    std::string uris;
    Time stamp = CurrentTime;

    Window target = 0, sendTo = 0;    // the XDND-aware window, and where its messages go (XdndProxy)
    long version = 5;
    bool accepted = false, awaitingStatus = false, finished = false;
    juce::uint32 positionSentMs = 0;
    int lastX = -1, lastY = -1;

    Atom atom (const char* n) { return XInternAtom (d, n, False); }

    bool open()
    {
        d = XOpenDisplay (nullptr);
        if (d == nullptr)
            return false;
        root = DefaultRootWindow (d);
        aAware = atom ("XdndAware");      aProxy = atom ("XdndProxy");       aEnter = atom ("XdndEnter");
        aPosition = atom ("XdndPosition"); aStatus = atom ("XdndStatus");    aLeave = atom ("XdndLeave");
        aDrop = atom ("XdndDrop");         aFinished = atom ("XdndFinished"); aSelection = atom ("XdndSelection");
        aTypeList = atom ("XdndTypeList"); aCopy = atom ("XdndActionCopy");   aUriList = atom ("text/uri-list");
        aTextPlain = atom ("text/plain");  aTargets = atom ("TARGETS");       aStamp = atom ("_FETCH_DRAG_TIME");

        XSetWindowAttributes wa {};
        wa.override_redirect = True;
        wa.event_mask = PropertyChangeMask;
        src = XCreateWindow (d, root, -100, -100, 1, 1, 0, CopyFromParent, InputOnly, CopyFromParent,
                             CWOverrideRedirect | CWEventMask, &wa);

        // a real server time for the selection (a zero-length property change reports it)
        XChangeProperty (d, src, aStamp, XA_STRING, 8, PropModeAppend, nullptr, 0);
        XFlush (d);
        for (int i = 0; i < 100 && stamp == CurrentTime; ++i)
        {
            XEvent e;
            if (XCheckTypedWindowEvent (d, src, PropertyNotify, &e))
                stamp = e.xproperty.time;
            else
                waitForEvents (10);
        }

        Atom types[] = { aUriList, aTextPlain };
        XChangeProperty (d, src, aTypeList, XA_ATOM, 32, PropModeReplace, reinterpret_cast<unsigned char*> (types), 2);
        XSetSelectionOwner (d, aSelection, src, stamp);
        return XGetSelectionOwner (d, aSelection) == src;
    }

    void close()
    {
        if (d == nullptr)
            return;
        if (XGetSelectionOwner (d, aSelection) == src)
            XSetSelectionOwner (d, aSelection, None, stamp);
        XDestroyWindow (d, src);
        XCloseDisplay (d);
        d = nullptr;
    }

    void waitForEvents (int ms)
    {
        XFlush (d);
        if (XPending (d) > 0)
            return;
        pollfd p { ConnectionNumber (d), POLLIN, 0 };
        ::poll (&p, 1, ms);
    }

    // the XDND version of w, 0 when it takes no drops
    long awareVersion (Window w)
    {
        Atom type = None;
        int format = 0;
        unsigned long n = 0, after = 0;
        unsigned char* data = nullptr;
        long v = 0;
        if (XGetWindowProperty (d, w, aAware, 0, 1, False, AnyPropertyType, &type, &format, &n, &after, &data) == Success
            && data != nullptr && n == 1 && format == 32)
            v = (long) *reinterpret_cast<unsigned long*> (data);
        if (data != nullptr)
            XFree (data);
        return v;
    }

    Window proxyOf (Window w)
    {
        Atom type = None;
        int format = 0;
        unsigned long n = 0, after = 0;
        unsigned char* data = nullptr;
        Window p = 0;
        if (XGetWindowProperty (d, w, aProxy, 0, 1, False, XA_WINDOW, &type, &format, &n, &after, &data) == Success
            && data != nullptr && n == 1 && format == 32)
            p = (Window) *reinterpret_cast<unsigned long*> (data);
        if (data != nullptr)
            XFree (data);
        return p;
    }

    // the outermost XDND-aware window under the pointer (a top-level window takes drops for its children)
    Window findTarget (int rx, int ry)
    {
        Window cur = root;
        for (int depth = 0; depth < 32; ++depth)
        {
            int x = 0, y = 0;
            Window child = None;
            if (! XTranslateCoordinates (d, root, cur, rx, ry, &x, &y, &child) || child == None)
                return 0;
            cur = child;
            XWindowAttributes wa {};
            if (XGetWindowAttributes (d, cur, &wa) && wa.override_redirect)
                return 0;   // a menu, tooltip or drag image (JUCE's are XDND-aware too), not a drop target
            if (awareVersion (cur) >= 3)
                return cur;
        }
        return 0;
    }

    void send (Atom type, long l1, long l2, long l3, long l4)
    {
        XEvent e {};
        e.xclient.type = ClientMessage;
        e.xclient.display = d;
        e.xclient.window = target;
        e.xclient.message_type = type;
        e.xclient.format = 32;
        e.xclient.data.l[0] = (long) src;
        e.xclient.data.l[1] = l1;
        e.xclient.data.l[2] = l2;
        e.xclient.data.l[3] = l3;
        e.xclient.data.l[4] = l4;
        XSendEvent (d, sendTo, False, NoEventMask, &e);
        XFlush (d);
    }

    void enter (Window w)
    {
        target = w;
        const auto proxy = proxyOf (w);
        sendTo = proxy != 0 ? proxy : w;
        version = juce::jmin (5L, awareVersion (w));
        accepted = awaitingStatus = false;
        lastX = lastY = -1;
        send (aEnter, version << 24, (long) aUriList, (long) aTextPlain, 0);
    }

    void leave()
    {
        if (target != 0)
            send (aLeave, 0, 0, 0, 0);
        target = sendTo = 0;
        accepted = awaitingStatus = false;
    }

    void position (int rx, int ry)
    {
        const auto now = juce::Time::getMillisecondCounter();
        if (rx == lastX && ry == lastY && ! (awaitingStatus && now - positionSentMs > 500))
            return;
        if (awaitingStatus && now - positionSentMs < 100)   // one at a time: wait for XdndStatus
            return;
        lastX = rx;
        lastY = ry;
        awaitingStatus = true;
        positionSentMs = now;
        send (aPosition, 0, ((long) rx << 16) | (ry & 0xffff), (long) stamp, (long) aCopy);
    }

    void serve (const XSelectionRequestEvent& r)
    {
        XEvent reply {};
        reply.xselection.type = SelectionNotify;
        reply.xselection.display = d;
        reply.xselection.requestor = r.requestor;
        reply.xselection.selection = r.selection;
        reply.xselection.target = r.target;
        reply.xselection.time = r.time;
        reply.xselection.property = None;
        const Atom prop = r.property != None ? r.property : r.target;
        if (r.selection == aSelection)
        {
            if (r.target == aTargets)
            {
                Atom t[] = { aTargets, aUriList, aTextPlain };
                XChangeProperty (d, r.requestor, prop, XA_ATOM, 32, PropModeReplace, reinterpret_cast<unsigned char*> (t), 3);
                reply.xselection.property = prop;
            }
            else if (r.target == aUriList || r.target == aTextPlain)
            {
                XChangeProperty (d, r.requestor, prop, r.target, 8, PropModeReplace,
                                 reinterpret_cast<const unsigned char*> (uris.data()), (int) uris.size());
                reply.xselection.property = prop;
            }
        }
        XSendEvent (d, r.requestor, False, NoEventMask, &reply);
        XFlush (d);
    }

    void handleEvents()
    {
        while (XPending (d) > 0)
        {
            XEvent e;
            XNextEvent (d, &e);
            if (e.type == SelectionRequest)
                serve (e.xselectionrequest);
            else if (e.type == ClientMessage && (Window) e.xclient.data.l[0] == target && target != 0)
            {
                if (e.xclient.message_type == aStatus)
                {
                    awaitingStatus = false;
                    accepted = (e.xclient.data.l[1] & 1) != 0;
                }
                else if (e.xclient.message_type == aFinished)
                    finished = true;
            }
        }
    }

    void run()
    {
        bool dropped = false;
        while (! quitting)
        {
            handleEvents();
            Window r = 0, c = 0;
            int rx = 0, ry = 0, wx = 0, wy = 0;
            unsigned int mask = 0;
            if (! XQueryPointer (d, root, &r, &c, &rx, &ry, &wx, &wy, &mask))
                break;
            if ((mask & Button1Mask) == 0)
            {
                dropped = true;
                break;
            }
            const Window w = findTarget (rx, ry);
            if (w != target)
            {
                leave();
                if (w != 0)
                    enter (w);
            }
            if (target != 0)
                position (rx, ry);
            waitForEvents (15);
        }

        if (dropped && target != 0)
        {
            // the last XdndStatus says whether the target takes the drop
            for (int i = 0; i < 30 && awaitingStatus && ! quitting; ++i)
            {
                waitForEvents (10);
                handleEvents();
            }
            if (accepted)
            {
                send (aDrop, 0, (long) stamp, 0, 0);
                // serve the target's requests for the files until it reports XdndFinished
                const auto until = juce::Time::getMillisecondCounter() + 10000;
                while (! finished && ! quitting && juce::Time::getMillisecondCounter() < until)
                {
                    waitForEvents (20);
                    handleEvents();
                }
                return;
            }
        }
        leave();
    }
};
} // namespace

bool isDragging() { return running.load(); }

bool startFileDrag (const juce::StringArray& paths)
{
    if (paths.isEmpty() || running.exchange (true))
        return false;
    std::string uris;
    for (auto& p : paths)
        uris += juce::URL (juce::File (p)).toString (false).toStdString() + "\r\n";

    const std::lock_guard<std::mutex> l (threadLock);
    if (worker.joinable())
        worker.join();   // the previous drag's thread, already done
    worker = std::thread ([uris] {
        Drag drag;
        drag.uris = uris;
        if (drag.open())
            drag.run();
        drag.close();
        running = false;
    });
    return true;
}
} // namespace xdnd

#else

namespace xdnd
{
bool startFileDrag (const juce::StringArray&) { return false; }
bool isDragging() { return false; }
}

#endif
