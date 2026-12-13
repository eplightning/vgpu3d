$source = @'
using System;
using System.Runtime.InteropServices;
using System.Text;
public static class ShellGeometry {
    [StructLayout(LayoutKind.Sequential)]
    public struct Rect {
        public int left, top, right, bottom;
        public override string ToString() {
            return String.Format("{0},{1} to {2},{3} ({4}x{5})",left,top,right,bottom,right-left,bottom-top);
        }
    }
    [StructLayout(LayoutKind.Sequential)]
    struct MonitorInfo { public int size; public Rect screen,work; public uint flags; }
    [DllImport("user32.dll")] static extern IntPtr SetThreadDpiAwarenessContext(IntPtr value);
    [DllImport("user32.dll")] static extern uint GetDpiForWindow(IntPtr window);
    [DllImport("user32.dll")] static extern uint GetDpiForSystem();
    [DllImport("user32.dll")] static extern bool GetWindowRect(IntPtr window, out Rect rect);
    [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr window);
    [DllImport("user32.dll")] static extern IntPtr MonitorFromWindow(IntPtr window, uint flags);
    [DllImport("user32.dll")] static extern bool GetMonitorInfo(IntPtr monitor, ref MonitorInfo info);
    [DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern IntPtr FindWindow(string name,string title);
    [DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern int GetClassName(IntPtr window,StringBuilder name,int capacity);
    delegate bool Callback(IntPtr window,IntPtr param);
    [DllImport("user32.dll")] static extern bool EnumChildWindows(IntPtr parent, Callback callback, IntPtr param);
    [DllImport("shcore.dll")] static extern int GetDpiForMonitor(IntPtr monitor,int type,out uint x,out uint y);
    public static string Read() {
        IntPtr old = SetThreadDpiAwarenessContext(new IntPtr(-4));
        try {
            StringBuilder output = new StringBuilder();
            IntPtr bar = FindWindow("Shell_TrayWnd",null);
            if (bar == IntPtr.Zero) return "No Shell_TrayWnd found";
            IntPtr monitor = MonitorFromWindow(bar,2);
            MonitorInfo info = new MonitorInfo();
            info.size = Marshal.SizeOf(info);
            GetMonitorInfo(monitor,ref info);
            uint x,y;
            GetDpiForMonitor(monitor,0,out x,out y);
            output.AppendFormat("screen={0} work={1} monitorDpi={2}x{3} systemDpi={4}\r\n",info.screen,info.work,x,y,GetDpiForSystem());
            Callback log = delegate(IntPtr h,IntPtr unused) {
                StringBuilder name = new StringBuilder(128);
                GetClassName(h,name,128);
                Rect r;
                GetWindowRect(h,out r);
                output.AppendFormat("{0} visible={1} dpi={2} rect={3}\r\n",name,IsWindowVisible(h),GetDpiForWindow(h),r);
                return true;
            };
            log(bar,IntPtr.Zero);
            EnumChildWindows(bar,log,IntPtr.Zero);
            return output.ToString();
        } finally { if (old != IntPtr.Zero) SetThreadDpiAwarenessContext(old); }
    }
}
'@
Add-Type -TypeDefinition $source -ErrorAction Stop
