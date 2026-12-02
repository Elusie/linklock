// ui_tool.cs -- small UI Automation helper for the tray agent: lists what the taskbar shows, clicks
// a notification-area icon, lists top-level windows and closes one by title. Used to verify the GUI
// without a human at the keyboard.
//
//   csc -out:out\ui_tool.exe -r:<WPF>\UIAutomationClient.dll -r:<WPF>\UIAutomationTypes.dll
//       -r:<WPF>\WindowsBase.dll tools\ui_tool.cs
//
//   ui_tool.exe tray                    notification-area buttons + rectangles
//   ui_tool.exe invoke <name>           invoke (left-click equivalent) the tray button whose name matches
//   ui_tool.exe windows                 top-level windows (title + class)
//   ui_tool.exe close <title>           close the top-level window whose title matches
//   ui_tool.exe dump <title>            the window's controls, with their enabled state
//   ui_tool.exe shot <title> <file.png> the window's own pixels, even while another app covers it
//   ui_tool.exe click <title> <x> <y>   post a left click at client coordinates (no real mouse move)
//   ui_tool.exe press <title> <name>    press a button/checkbox control inside the window, by name
//   ui_tool.exe key <title> <key>       post a key: left right up down tab return space
//
// shot / click / key exist because driving the real mouse would move the pointer over the user's
// screen, and a desktop screenshot is useless while a fullscreen app (DaVinci Resolve) composites over
// everything else. PrintWindow and posted messages reach the window itself, unseen and off-screen.
using System;
using System.Drawing;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;
using System.Windows.Automation;

class UiTool
{
    [StructLayout(LayoutKind.Sequential)] struct RECT { public int left, top, right, bottom; }

    [DllImport("user32.dll")] static extern bool PrintWindow(IntPtr hwnd, IntPtr hdcBlt, uint flags);
    [DllImport("user32.dll")] static extern bool GetWindowRect(IntPtr hwnd, out RECT r);
    [DllImport("user32.dll")] static extern bool MoveWindow(IntPtr hwnd, int x, int y, int w, int h, bool repaint);
    [DllImport("user32.dll")] static extern IntPtr SendMessageW(IntPtr h, uint msg, IntPtr w, IntPtr l);

    const uint WM_LBUTTONDOWN = 0x0201, WM_LBUTTONUP = 0x0202, WM_KEYDOWN = 0x0100, WM_KEYUP = 0x0101;
    const uint BM_CLICK = 0x00F7;    // press a BUTTON/CheckBox control, as a click would

    static int LParam(int x, int y) { return (y << 16) | (x & 0xFFFF); }

    // A probe that crashes is worse than a probe that says nothing: an unhandled exception here opens
    // a .NET error window on the user's desktop, and she cannot tell that it is a development tool and
    // not LinkLock itself. Every path therefore ends in one printed line and an exit code.
    static int Main(string[] argv)
    {
        try
        {
            return Run(argv);
        }
        catch (Exception ex)
        {
            Console.WriteLine("ui_tool: " + ex.GetType().Name + ": " + ex.Message);
            return 2;
        }
    }

    static int Run(string[] argv)
    {
        string cmd = argv.Length > 0 ? argv[0].ToLower() : "tray";
        string want = argv.Length > 1 ? argv[1].ToLower() : "";
        AutomationElement root = AutomationElement.RootElement;

        if (cmd == "tray")
        {
            AutomationElement taskbar = root.FindFirst(TreeScope.Children,
                new PropertyCondition(AutomationElement.ClassNameProperty, "Shell_TrayWnd"));
            if (taskbar == null) { Console.WriteLine("Shell_TrayWnd not found"); return 1; }
            Walk(taskbar, 0);
            return 0;
        }

        if (cmd == "windows")
        {
            foreach (AutomationElement w in root.FindAll(TreeScope.Children, Condition.TrueCondition))
            {
                Console.WriteLine(string.Format("'{0}' class='{1}'", w.Current.Name, w.Current.ClassName));
            }
            return 0;
        }

        if (cmd == "invoke")
        {
            AutomationElement taskbar = root.FindFirst(TreeScope.Children,
                new PropertyCondition(AutomationElement.ClassNameProperty, "Shell_TrayWnd"));
            if (taskbar == null) { Console.WriteLine("Shell_TrayWnd not found"); return 1; }
            foreach (AutomationElement b in taskbar.FindAll(TreeScope.Descendants,
                         new PropertyCondition(AutomationElement.ControlTypeProperty, ControlType.Button)))
            {
                if ((b.Current.Name ?? "").ToLower().Contains(want))
                {
                    object pat;
                    if (b.TryGetCurrentPattern(InvokePattern.Pattern, out pat))
                    {
                        ((InvokePattern)pat).Invoke();
                        Console.WriteLine("invoked '" + b.Current.Name + "'");
                        return 0;
                    }
                    Console.WriteLine("found '" + b.Current.Name + "' but it is not invokable");
                    return 1;
                }
            }
            Console.WriteLine("no tray button matching '" + want + "'");
            return 1;
        }

        if (cmd == "dump")
        {
            foreach (AutomationElement w in root.FindAll(TreeScope.Children, Condition.TrueCondition))
            {
                if ((w.Current.Name ?? "").ToLower().Contains(want))
                {
                    Walk(w, 0);
                    return 0;
                }
            }
            Console.WriteLine("no window matching '" + want + "'");
            return 1;
        }

        if (cmd == "close")
        {
            AutomationElement w = FindWindow(root, argv.Length > 1 ? argv[1] : "");
            if (w == null) { Console.WriteLine("no window matching '" + want + "'"); return 1; }
            object pat;
            if (w.TryGetCurrentPattern(WindowPattern.Pattern, out pat))
            {
                ((WindowPattern)pat).Close();
                Console.WriteLine("closed '" + w.Current.Name + "'");
                return 0;
            }
            Console.WriteLine("found '" + w.Current.Name + "' but it has no window pattern");
            return 1;
        }

        if (cmd == "shot")
        {
            AutomationElement w = FindWindow(root, argv.Length > 1 ? argv[1] : "");
            if (w == null) { Console.WriteLine("no window matching '" + want + "'"); return 1; }
            string file = argv.Length > 2 ? argv[2] : "shot.png";
            IntPtr hwnd = new IntPtr(w.Current.NativeWindowHandle);
            RECT r;
            GetWindowRect(hwnd, out r);
            int wd = r.right - r.left, ht = r.bottom - r.top;
            if (wd <= 0 || ht <= 0) { Console.WriteLine("window has no size"); return 1; }

            Bitmap bmp = new Bitmap(wd, ht, PixelFormat.Format32bppArgb);
            using (Graphics g = Graphics.FromImage(bmp))
            {
                IntPtr hdc = g.GetHdc();
                // PW_RENDERFULLCONTENT (2): without it the child controls (buttons, dropdowns) come
                // back as holes in an otherwise correct window.
                bool ok = PrintWindow(hwnd, hdc, 2);
                g.ReleaseHdc(hdc);
                Console.WriteLine(string.Format("printwindow={0} {1}x{2}", ok, wd, ht));
            }
            bmp.Save(file, ImageFormat.Png);
            Console.WriteLine("wrote " + file);
            return 0;
        }

        if (cmd == "click")
        {
            AutomationElement w = FindWindow(root, argv.Length > 1 ? argv[1] : "");
            if (w == null) { Console.WriteLine("no window matching '" + want + "'"); return 1; }
            IntPtr hwnd = new IntPtr(w.Current.NativeWindowHandle);
            int x = int.Parse(argv[2]), y = int.Parse(argv[3]);
            SendMessageW(hwnd, WM_LBUTTONDOWN, new IntPtr(1), new IntPtr(LParam(x, y)));
            SendMessageW(hwnd, WM_LBUTTONUP, IntPtr.Zero, new IntPtr(LParam(x, y)));
            Console.WriteLine(string.Format("clicked {0},{1} in '{2}'", x, y, w.Current.Name));
            return 0;
        }

        if (cmd == "press")
        {
            // A real BUTTON/CheckBox child never sees a WM_LBUTTONDOWN posted to the parent: the
            // parent would hit-test and forward it, which a posted message skips. So post the mouse
            // messages to the control's OWN window, in its own client coordinates. (BM_CLICK is not
            // enough: it only notifies parents of buttons created with BS_NOTIFY, and these buttons
            // are plain BS_PUSHBUTTON, which is why a BM_CLICK press did nothing at all.)
            AutomationElement w = FindWindow(root, argv.Length > 1 ? argv[1] : "");
            if (w == null) { Console.WriteLine("no window matching '" + want + "'"); return 1; }
            string ctl = argv.Length > 2 ? argv[2] : "";
            AutomationElement c = w.FindFirst(TreeScope.Descendants,
                new PropertyCondition(AutomationElement.NameProperty, ctl));
            if (c == null) { Console.WriteLine("no control named '" + ctl + "' in '" + w.Current.Name + "'"); return 1; }
            IntPtr ch = new IntPtr(c.Current.NativeWindowHandle);
            if (ch == IntPtr.Zero) { Console.WriteLine("control '" + ctl + "' has no window handle"); return 1; }
            System.Windows.Rect r = c.Current.BoundingRectangle;
            int x = (int)(r.Width / 2), y = (int)(r.Height / 2);
            Console.WriteLine(string.Format("pressing '{0}' class='{1}' enabled={2} hwnd={3} at {4}x{5} of '{6}' rect={7},{8} {9}x{10}",
                ctl, c.Current.ClassName, c.Current.IsEnabled, ch.ToInt64(), x, y, w.Current.Name,
                (int)r.Left, (int)r.Top, (int)r.Width, (int)r.Height));
            SendMessageW(ch, WM_LBUTTONDOWN, new IntPtr(1), new IntPtr(LParam(x, y)));
            SendMessageW(ch, WM_LBUTTONUP, IntPtr.Zero, new IntPtr(LParam(x, y)));
            Console.WriteLine("pressed");
            return 0;
        }

        if (cmd == "key")
        {
            AutomationElement w = FindWindow(root, argv.Length > 1 ? argv[1] : "");
            if (w == null) { Console.WriteLine("no window matching '" + want + "'"); return 1; }
            IntPtr hwnd = new IntPtr(w.Current.NativeWindowHandle);
            string k = argv.Length > 2 ? argv[2].ToLower() : "";
            ushort vk = 0;
            if (k == "left") vk = 0x25;
            else if (k == "right") vk = 0x27;
            else if (k == "up") vk = 0x26;
            else if (k == "down") vk = 0x28;
            else if (k == "tab") vk = 0x09;
            else if (k == "return") vk = 0x0D;
            else if (k == "space") vk = 0x20;
            else { Console.WriteLine("unknown key '" + k + "'"); return 1; }
            SendMessageW(hwnd, WM_KEYDOWN, new IntPtr(vk), IntPtr.Zero);
            SendMessageW(hwnd, WM_KEYUP, new IntPtr(vk), new IntPtr(-1073741823));
            Console.WriteLine(string.Format("sent {0} to '{1}'", k, w.Current.Name));
            return 0;
        }

        if (cmd == "resize")
        {
            // Resize by window rect, so a test can ask for a small window and see whether the
            // painting still fits. Nothing here touches the pointer or the displays.
            AutomationElement w = FindWindow(root, argv.Length > 1 ? argv[1] : "");
            if (w == null) { Console.WriteLine("no window matching '" + want + "'"); return 1; }
            IntPtr hwnd = new IntPtr(w.Current.NativeWindowHandle);
            int nw = argv.Length > 2 ? int.Parse(argv[2]) : 900;
            int nh = argv.Length > 3 ? int.Parse(argv[3]) : 600;
            RECT r; GetWindowRect(hwnd, out r);
            bool ok = MoveWindow(hwnd, r.left, r.top, nw, nh, true);
            Console.WriteLine(string.Format("resize '{0}' -> {1}x{2}: {3}", w.Current.Name, nw, nh, ok));
            return ok ? 0 : 1;
        }

        Console.WriteLine("usage: tray | invoke <name> | windows | dump <title> | close <title> | " +
                          "shot <title> <file.png> | click <title> <x> <y> | press <title> <control> | " +
                          "key <title> <key> | resize <title> <w> <h>");
        return 1;
    }

    static AutomationElement FindWindow(AutomationElement root, string title)
    {
        if (title == "") { return null; }
        foreach (AutomationElement w in root.FindAll(TreeScope.Children, Condition.TrueCondition))
        {
            if ((w.Current.Name ?? "").ToLower().Contains(title.ToLower())) { return w; }
        }
        return null;
    }

    static void Walk(AutomationElement e, int depth)
    {
        // The window can close between the moment an element was found and the moment its properties
        // are read; the UIAutomation library answers that with an exception, which used to be fatal.
        string name, cls, ct;
        System.Windows.Rect r;
        try
        {
            name = e.Current.Name ?? "";
            cls = e.Current.ClassName ?? "";
            ct = e.Current.ControlType.ProgrammaticName.Replace("ControlType.", "");
            r = e.Current.BoundingRectangle;
        }
        catch (Exception ex)
        {
            Console.WriteLine(string.Format("{0}<element went away: {1}>", new string(' ', depth * 2),
                                            ex.GetType().Name));
            return;
        }
        // Enabled is printed because a read-only (--view) window is supposed to show its controls
        // greyed out, and a window hidden behind another app cannot be checked by looking at it.
        Console.WriteLine(string.Format("{0}{1} cls='{2}' name='{3}' enabled={4} rect=[{5},{6} {7}x{8}]",
            new string(' ', depth * 2), ct, cls, name, e.Current.IsEnabled,
            (int)r.Left, (int)r.Top, (int)(r.Right - r.Left), (int)(r.Bottom - r.Top)));

        foreach (AutomationElement c in e.FindAll(TreeScope.Children, Condition.TrueCondition))
        {
            Walk(c, depth + 1);
        }
    }
}
