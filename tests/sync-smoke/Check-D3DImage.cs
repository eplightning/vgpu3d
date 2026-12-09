// SPDX-License-Identifier: MIT
using System;
using System.Diagnostics;
using System.Drawing;
using System.Runtime.InteropServices;
using System.Windows;
using System.Windows.Controls;
using Image = System.Windows.Controls.Image;
using System.Windows.Interop;
using System.Windows.Threading;

public static class D3DImageSmoke
{
    [DllImport("CheckD3DImage.dll", CallingConvention = CallingConvention.Cdecl)]
    private static extern int CreateD3DImageSurface(IntPtr window, int source,
                                                        out IntPtr state, out IntPtr surface);

    [DllImport("CheckD3DImage.dll", CallingConvention = CallingConvention.Cdecl)]
    private static extern int CheckD3DImageTransfer(IntPtr window, IntPtr state, int opaque);

    [DllImport("CheckD3DImage.dll", CallingConvention = CallingConvention.Cdecl)]
    private static extern int DrawD3DImageSurface(IntPtr state, uint color);

    [DllImport("CheckD3DImage.dll", CallingConvention = CallingConvention.Cdecl)]
    private static extern void DestroyD3DImageSurface(IntPtr state);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern IntPtr LoadLibrary(string path);

    private sealed class ProbeImage : D3DImage
    {
        public System.Windows.Media.Imaging.BitmapSource ReadBackBuffer()
        {
            return CopyBackBuffer();
        }
    }

    private static Color ScreenPixel(FrameworkElement element)
    {
        var point = element.PointToScreen(new System.Windows.Point(element.ActualWidth / 2, element.ActualHeight / 2));
        using (var sample = new Bitmap(1, 1)) {
            using (var graphics = Graphics.FromImage(sample))
                graphics.CopyFromScreen((int)point.X, (int)point.Y, 0, 0, sample.Size);
            return sample.GetPixel(0, 0);
        }
    }

    private static bool Matches(Color actual, Color expected)
    {
        return Math.Abs(actual.R - expected.R) <= 8 && Math.Abs(actual.G - expected.G) <= 8 &&
               Math.Abs(actual.B - expected.B) <= 8;
    }

    public static bool RunPlain(bool software)
    {
        if (software)
            System.Windows.Media.RenderOptions.ProcessRenderMode = RenderMode.SoftwareOnly;
        var control = new Border { Background = System.Windows.Media.Brushes.Lime };
        var window = new Window {
            Title = "Plain WPF window (" + (software ? "software" : "default rendering") + ")",
            Width = 360,
            Height = 260,
            WindowStartupLocation = WindowStartupLocation.CenterScreen,
            Topmost = true,
            Content = control
        };
        var clock = new Stopwatch();
        var timer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(120) };
        bool sawGreen = false;
        timer.Tick += delegate {
            var pixel = ScreenPixel(control);
            sawGreen = Matches(pixel, Color.Lime);
            if (sawGreen || clock.ElapsedMilliseconds > 2000) {
                Console.WriteLine("Plain WPF pixel RGB={0},{1},{2} render tier={3} software={4}",
                                  pixel.R, pixel.G, pixel.B,
                                  System.Windows.Media.RenderCapability.Tier >> 16, software);
                window.Close();
            }
        };
        window.Loaded += delegate {
            if (!clock.IsRunning) {
                clock.Start();
                timer.Start();
            }
        };
        try {
            window.ShowDialog();
        } finally {
            timer.Stop();
        }
        return sawGreen;
    }

    public static bool Run(string library, int source)
    {
        if (LoadLibrary(library) == IntPtr.Zero)
            throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error());
        var colors = new[] { Color.FromArgb(220, 48, 30), Color.FromArgb(28, 95, 211) };
        var d3d = new ProbeImage();
        var image = new Image { Source = d3d };
        var reference = new Border { Height = 24, Background = System.Windows.Media.Brushes.Lime };
        var layout = new DockPanel();
        DockPanel.SetDock(reference, Dock.Top);
        layout.Children.Add(reference);
        layout.Children.Add(image);
        var window = new Window {
            Title = "D3D9On12 WPF D3DImage (" + (source == 2 ? "D3D11 source" : source == 1 ? "shared source" : "private source") + ")",
            Width = 420,
            Height = 320,
            WindowStartupLocation = WindowStartupLocation.CenterScreen,
            Topmost = true,
            Background = System.Windows.Media.Brushes.Black,
            Content = layout
        };
        var timer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(60) };
        var clock = new Stopwatch();
        IntPtr state = IntPtr.Zero, surface = IntPtr.Zero;
        int confirmed = 0;
        Color lastColor = Color.Empty;
        int submitted = 0, sampleCount = 0, previousMatch = -1;
        bool referenceSeen = false;
        const int frameCount = 4;
        var lockTimeout = new Duration(TimeSpan.FromMilliseconds(50));

        timer.Tick += delegate {
            try {
                if (clock.Elapsed > TimeSpan.FromSeconds(6)) {
                    Console.WriteLine("FAIL WPF timeout, confirmed " + confirmed +
                                      ", front buffer available=" + d3d.IsFrontBufferAvailable +
                                      ", surface=" + d3d.PixelWidth + "x" + d3d.PixelHeight +
                                      ", draws=" + submitted + ", samples=" + sampleCount +
                                      ", desktop reference=" + referenceSeen + ", last RGB=" +
                                      lastColor.R + "," + lastColor.G + "," + lastColor.B +
                                      ", WPF render tier=" + (System.Windows.Media.RenderCapability.Tier >> 16));
                    if (d3d.TryLock(lockTimeout)) {
                        try {
                            var copy = d3d.ReadBackBuffer();
                            if (copy != null) {
                                var pixel = new byte[4];
                                var converted = new System.Windows.Media.Imaging.FormatConvertedBitmap(
                                    copy, System.Windows.Media.PixelFormats.Bgra32, null, 0);
                                converted.CopyPixels(new Int32Rect(copy.PixelWidth / 2, copy.PixelHeight / 2, 1, 1),
                                                     pixel, 4, 0);
                                Console.WriteLine("WPF software back-buffer pixel: ARGB={0},{1},{2},{3}",
                                                  pixel[3], pixel[2], pixel[1], pixel[0]);
                            } else {
                                Console.WriteLine("WPF software back-buffer copy returned null.");
                            }
                        } finally {
                            d3d.Unlock();
                        }
                    }
                    window.Close();
                    return;
                }
                if (!d3d.IsFrontBufferAvailable)
                    return;

                if (submitted > 0 && image.ActualWidth > 0 && image.ActualHeight > 0) {
                    var actual = ScreenPixel(image);
                    var indicator = ScreenPixel(reference);
                    referenceSeen |= Matches(indicator, Color.Lime);
                    if (sampleCount++ == 0)
                        Console.WriteLine("WPF first screen sample: image RGB={0},{1},{2} reference RGB={3},{4},{5}",
                                          actual.R, actual.G, actual.B, indicator.R, indicator.G, indicator.B);
                    lastColor = actual;
                    int match = Matches(actual, colors[0]) ? 0 : Matches(actual, colors[1]) ? 1 : -1;
                    if (match >= 0 && match != previousMatch) {
                        previousMatch = match;
                        Console.WriteLine("WPF displayed {0}: RGB={1},{2},{3}", ++confirmed, actual.R, actual.G, actual.B);
                    }
                    if (confirmed == frameCount) {
                        window.Close();
                        return;
                    }
                }

                if (!d3d.TryLock(lockTimeout))
                    return;
                try {
                    var color = colors[(int)(clock.ElapsedMilliseconds / 480 % colors.Length)];
                    d3d.SetBackBuffer(D3DResourceType.IDirect3DSurface9, surface, false);
                    Marshal.ThrowExceptionForHR(DrawD3DImageSurface(state, (uint)color.ToArgb()));
                    d3d.AddDirtyRect(new Int32Rect(0, 0, d3d.PixelWidth, d3d.PixelHeight));
                    ++submitted;
                } finally {
                    d3d.Unlock();
                }
            } catch (Exception error) {
                Console.WriteLine("FAIL WPF frame: " + error);
                window.Close();
            }
        };
        window.SourceInitialized += delegate {
            var hwnd = new WindowInteropHelper(window).Handle;
            int hr = CreateD3DImageSurface(hwnd, source, out state, out surface);
            Console.WriteLine("D3D9On12 {0} BGRA back buffer: 0x{1:x8}", source == 2 ? "D3D11 legacy" : source == 1 ? "legacy" : "private", hr);
            Marshal.ThrowExceptionForHR(hr);
            if (source == 1 && Environment.GetEnvironmentVariable("VGPU_D3D12_LATE_SHARE") != "1" &&
                Environment.GetEnvironmentVariable("VGPU_WPF_SKIP_NATIVE_TRANSFER") != "1") {
                Console.WriteLine("Native WPF-style BGRA transfer completed={0}",
                                  CheckD3DImageTransfer(hwnd, state, 0) != 0);
                Console.WriteLine("Native WPF-style BGRX transfer completed={0}",
                                  CheckD3DImageTransfer(hwnd, state, 1) != 0);
            }
            clock.Start();
            timer.Start();
        };

        try {
            window.ShowDialog();
        } finally {
            timer.Stop();
            try {
                if (d3d.TryLock(lockTimeout)) {
                    try {
                        d3d.SetBackBuffer(D3DResourceType.IDirect3DSurface9, IntPtr.Zero, false);
                    } finally {
                        d3d.Unlock();
                    }
                }
            } finally {
                DestroyD3DImageSurface(state);
            }
        }
        return confirmed == frameCount;
    }
}
