// tray_probe.cs -- lists what the notification area currently shows, with screen rectangles, so the
// tray icon of a running app can be found and clicked without guessing coordinates.
//
//   C:\Windows\Microsoft.NET\Framework64\v4.0.30319\csc.exe /target:exe /out:out\tray_probe.exe
//       /r:UIAutomationClient.dll /r:UIAutomationTypes.dll tools\tray_probe.cs
using System;
using System.Windows.Automation;

class TrayProbe
{
    static void Main()
    {
        AutomationElement root = AutomationElement.RootElement;
        Condition tray = new PropertyCondition(AutomationElement.ClassNameProperty, "Shell_TrayWnd");
        AutomationElement taskbar = root.FindFirst(TreeScope.Children, tray);
        if (taskbar == null) { Console.WriteLine("Shell_TrayWnd not found"); return; }

        Walk(taskbar, 0);
    }

    static void Walk(AutomationElement e, int depth)
    {
        AutomationElement el = e;
        string name = el.Current.Name ?? "";
        string cls = el.Current.ClassName ?? "";
        string ct = el.Current.ControlType.ProgrammaticName.Replace("ControlType.", "");
        var r = el.Current.BoundingRectangle;
        Console.WriteLine(string.Format("{0}{1} cls='{2}' name='{3}' rect=[{4},{5} {6}x{7}]",
            new string(' ', depth * 2), ct, cls, name,
            (int)r.Left, (int)r.Top, (int)(r.Right - r.Left), (int)(r.Bottom - r.Top)));

        foreach (AutomationElement c in el.FindAll(TreeScope.Children, Condition.TrueCondition))
        {
            Walk(c, depth + 1);
        }
    }
}
