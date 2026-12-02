// theme_probe.cs -- does the unpublished uxtheme app mode actually darken the ordinary common
// controls (button, checkbox, combobox, edit) on THIS build of Windows?
//
// lkui.cpp paints its canvas, tiles, tabs and labels itself, so it can follow the Windows dark
// setting on its own; the buttons and dropdowns belong to comctl32. This probe answers whether the
// ordinal-135 call is enough for those, or whether they have to be drawn by hand. It prints the
// return code, paints one window and saves it, and the pixel is sampled afterwards.
//
// It creates a window of its own on screen and touches nothing else: no display set, no driver.
//
//   build:  csc /target:exe /out:out\theme_probe.exe tools\theme_probe.cs
//   run:    out\theme_probe.exe dark out\probe_dark.png
//           out\theme_probe.exe darkiso out\probe_darkiso.png
//           out\theme_probe.exe light out\probe_light.png
using System;
using System.Drawing;
using System.Runtime.InteropServices;
using System.Windows.Forms;

class ThemeProbe
{
    [DllImport("uxtheme.dll", EntryPoint = "#135", SetLastError = true)]
    static extern int SetPreferredAppMode(bool dark);

    [DllImport("uxtheme.dll", EntryPoint = "#136")]
    static extern void FlushMenuThemes();

    [DllImport("uxtheme.dll", CharSet = CharSet.Unicode)]
    static extern int SetWindowTheme(IntPtr hwnd, string pszSubAppName, string pszSubIdList);

    static void Main(string[] argv)
    {
        string mode = argv.Length > 0 ? argv[0] : "light";
        string file = argv.Length > 1 ? argv[1] : "probe.png";

        if (mode != "light")
        {
            try
            {
                int hr = SetPreferredAppMode(true);
                Console.WriteLine("SetPreferredAppMode(dark) -> 0x" + hr.ToString("X8"));
                FlushMenuThemes();
            }
            catch (Exception e) { Console.WriteLine("ordinal 135 unusable: " + e.Message); }
        }
        else
        {
            try { Console.WriteLine("SetPreferredAppMode(light) -> 0x" + SetPreferredAppMode(false).ToString("X8")); }
            catch (Exception e) { Console.WriteLine("ordinal 135 unusable: " + e.Message); }
        }

        Console.WriteLine("os build: " + Environment.OSVersion.Version);

        Form f = new Form();
        f.Text = "theme probe (" + mode + ")";
        f.Width = 460; f.Height = 320; f.ShowInTaskbar = false;
        f.FormBorderStyle = FormBorderStyle.FixedSingle;
        Button b = new Button(); b.Text = "A push button"; b.Left = 24; b.Top = 24; b.Width = 190; b.Height = 44;
        CheckBox c = new CheckBox(); c.Text = "A checkbox"; c.Left = 24; c.Top = 88; c.Width = 220;
        ComboBox cb = new ComboBox(); cb.Left = 24; cb.Top = 128; cb.Width = 190;
        cb.Items.Add("a dropdown"); cb.SelectedIndex = 0;
        TextBox t = new TextBox(); t.Left = 24; t.Top = 180; t.Width = 190; t.Text = "an edit box";
        Label l = new Label(); l.Text = "a label"; l.Left = 24; l.Top = 226; l.Width = 190;
        f.Controls.AddRange(new Control[] { b, c, cb, t, l });

        f.Shown += delegate
        {
            Bitmap bmp = new Bitmap(f.Width, f.Height);
            f.DrawToBitmap(bmp, new Rectangle(0, 0, f.Width, f.Height));
            if (mode == "darkiso")
            {
                // The other route people use on Windows 11: ask the theme engine to isolate this
                // window as dark. Applied after the fact, so the shot cannot show it - the point is
                // to see whether the call is accepted at all.
                Console.WriteLine("SetWindowTheme(Darkmode_Isolated) -> " +
                                  SetWindowTheme(f.Handle, "Darkmode_Isolated", "Darkmode_Isolated"));
            }
            // Sample the faces: button, combobox, edit.
            Console.WriteLine("button   " + Row(bmp, b));
            Console.WriteLine("combo    " + Row(bmp, cb));
            Console.WriteLine("edit     " + Row(bmp, t));
            Console.WriteLine("form bg  #" + Hex(bmp.GetPixel(f.Width / 2, f.Height - 24)));
            bmp.Save(file);
            Console.WriteLine("wrote " + file);
            f.Close();
        };
        Application.Run(f);
    }

    static string Row(Bitmap bmp, Control c)
    {
        Rectangle r = c.RectangleToScreen(c.ClientRectangle);
        string s = "";
        for (int i = 1; i <= 5; i++)
        {
            int x = r.Left + (r.Width * i) / 6;
            int y = r.Top + (r.Height / 2);
            s += "#" + Hex(bmp.GetPixel(x, y)) + " ";
        }
        return s;
    }

    static string Hex(Color c) { return c.R.ToString("X2") + c.G.ToString("X2") + c.B.ToString("X2"); }
}
