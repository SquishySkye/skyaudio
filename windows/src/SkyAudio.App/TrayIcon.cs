using System.Runtime.InteropServices;

namespace SkyAudio.App;

/// <summary>
/// Symbol im Infobereich der Taskleiste. WinUI 3 bringt dafür nichts mit, deshalb über die Windows-Schnittstellen
/// Shell_NotifyIcon und ein eigenes unsichtbares Fenster, das die Klicks auf das Symbol empfängt.
/// </summary>
internal sealed class TrayIcon : IDisposable
{
    private const int WM_NULL = 0, WM_DESTROY = 2, WM_LBUTTONUP = 0x202, WM_RBUTTONUP = 0x205, WM_APP = 0x8000;
    private const int TrayMessage = WM_APP + 1;
    private const uint NIM_ADD = 0, NIM_MODIFY = 1, NIM_DELETE = 2, NIF_MESSAGE = 1, NIF_ICON = 2, NIF_TIP = 4;
    private const uint TPM_RETURNCMD = 0x100, TPM_NONOTIFY = 0x80, MF_STRING = 0;
    private const uint IMAGE_ICON = 1, LR_LOADFROMFILE = 0x10;
    private const int MenuOpen = 1, MenuQuit = 2, MenuToggle = 3;
    private const string ClassName = "SkyAudioTrayWindow";

    private delegate IntPtr WndProc(IntPtr window, uint message, IntPtr wParam, IntPtr lParam);

    // Muss so lange leben wie das Fenster: Sonst räumt der Garbage Collector den Rückruf weg, und Windows springt ins Leere
    private readonly WndProc _proc;
    private readonly Action _open;
    private readonly Action _quit;
    private readonly Action _toggle;
    private string _tip = "SkyAudio";
    private readonly IntPtr _window;
    private readonly IntPtr _icon;
    private readonly uint _taskbarCreated;

    /// <param name="toggle">Menüpunkt "Senden an/aus"</param>
    public TrayIcon(string iconPath, Action open, Action toggle, Action quit)
    {
        _open = open;
        _toggle = toggle;
        _quit = quit;
        _proc = HandleMessage;
        var module = GetModuleHandleW(null);
        var windowClass = new WNDCLASSEXW
        {
            cbSize = (uint)Marshal.SizeOf<WNDCLASSEXW>(),
            lpfnWndProc = Marshal.GetFunctionPointerForDelegate(_proc),
            hInstance = module,
            lpszClassName = ClassName,
        };
        RegisterClassExW(ref windowClass);
        _window = CreateWindowExW(0, ClassName, "SkyAudio", 0, 0, 0, 0, 0, IntPtr.Zero, IntPtr.Zero, module, IntPtr.Zero);
        _icon = LoadImageW(IntPtr.Zero, iconPath, IMAGE_ICON, 0, 0, LR_LOADFROMFILE);
        // Startet der Explorer neu, ist das Symbol weg; diese Meldung sagt, wann es neu eingetragen werden muss
        _taskbarCreated = RegisterWindowMessageW("TaskbarCreated");
        Add();
    }

    private NOTIFYICONDATAW Data() => new()
    {
        cbSize = (uint)Marshal.SizeOf<NOTIFYICONDATAW>(),
        hWnd = _window,
        uID = 1,
        uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP,
        uCallbackMessage = TrayMessage,
        hIcon = _icon,
        szTip = _tip,
    };

    private void Add()
    {
        var data = Data();
        Shell_NotifyIconW(NIM_ADD, ref data);
    }

    /// <summary>Unsichtbares Fenster des Symbols; gibt Meldungen unverändert an DefWindowProc (Ziel der Medientaste).</summary>
    public IntPtr Handle => _window;

    /// <summary>Text beim Darüberfahren, z. B. "Ton läuft über Küche". Windows erlaubt höchstens 127 Zeichen.</summary>
    public void SetTooltip(string text)
    {
        _tip = text.Length > 127 ? text[..127] : text;
        var data = Data();
        Shell_NotifyIconW(NIM_MODIFY, ref data);
    }

    private IntPtr HandleMessage(IntPtr window, uint message, IntPtr wParam, IntPtr lParam)
    {
        if (message == _taskbarCreated && _taskbarCreated != 0)
        {
            Add();
        }
        else if (message == TrayMessage)
        {
            var mouse = (int)(lParam.ToInt64() & 0xFFFF);
            if (mouse == WM_LBUTTONUP) _open();
            else if (mouse == WM_RBUTTONUP) ShowMenu();
        }
        return DefWindowProcW(window, message, wParam, lParam);
    }

    private void ShowMenu()
    {
        var menu = CreatePopupMenu();
        AppendMenuW(menu, MF_STRING, MenuOpen, "Öffnen");
        AppendMenuW(menu, MF_STRING, MenuToggle, "Senden an/aus");
        AppendMenuW(menu, MF_STRING, MenuQuit, "Beenden");
        GetCursorPos(out var position);
        // Ohne Vordergrund schließt das Menü nicht beim Klick daneben; WM_NULL ist die dokumentierte Ergänzung dazu
        SetForegroundWindow(_window);
        var choice = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, position.X, position.Y, 0, _window, IntPtr.Zero);
        PostMessageW(_window, WM_NULL, IntPtr.Zero, IntPtr.Zero);
        DestroyMenu(menu);
        if (choice == MenuOpen) _open();
        else if (choice == MenuToggle) _toggle();
        else if (choice == MenuQuit) _quit();
    }

    public void Dispose()
    {
        var data = Data();
        Shell_NotifyIconW(NIM_DELETE, ref data);
        DestroyWindow(_window);
        if (_icon != IntPtr.Zero) DestroyIcon(_icon);
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct POINT
    {
        public int X, Y;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct WNDCLASSEXW
    {
        public uint cbSize, style;
        public IntPtr lpfnWndProc;
        public int cbClsExtra, cbWndExtra;
        public IntPtr hInstance, hIcon, hCursor, hbrBackground;
        public string lpszMenuName, lpszClassName;
        public IntPtr hIconSm;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct NOTIFYICONDATAW
    {
        public uint cbSize;
        public IntPtr hWnd;
        public uint uID, uFlags, uCallbackMessage;
        public IntPtr hIcon;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)] public string szTip;
        public uint dwState, dwStateMask;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string szInfo;
        public uint uVersion;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 64)] public string szInfoTitle;
        public uint dwInfoFlags;
        public Guid guidItem;
        public IntPtr hBalloonIcon;
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] private static extern IntPtr GetModuleHandleW(string name);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] private static extern ushort RegisterClassExW(ref WNDCLASSEXW windowClass);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] private static extern IntPtr CreateWindowExW(uint exStyle, string className, string title, uint style, int x, int y, int width, int height, IntPtr parent, IntPtr menu, IntPtr instance, IntPtr param);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] private static extern IntPtr DefWindowProcW(IntPtr window, uint message, IntPtr wParam, IntPtr lParam);
    [DllImport("user32.dll")] private static extern bool DestroyWindow(IntPtr window);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] private static extern IntPtr LoadImageW(IntPtr instance, string name, uint type, int width, int height, uint flags);
    [DllImport("user32.dll")] private static extern bool DestroyIcon(IntPtr icon);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] private static extern uint RegisterWindowMessageW(string name);
    [DllImport("shell32.dll", CharSet = CharSet.Unicode)] private static extern bool Shell_NotifyIconW(uint message, ref NOTIFYICONDATAW data);
    [DllImport("user32.dll")] private static extern IntPtr CreatePopupMenu();
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] private static extern bool AppendMenuW(IntPtr menu, uint flags, nint id, string text);
    [DllImport("user32.dll")] private static extern int TrackPopupMenu(IntPtr menu, uint flags, int x, int y, int reserved, IntPtr window, IntPtr rect);
    [DllImport("user32.dll")] private static extern bool DestroyMenu(IntPtr menu);
    [DllImport("user32.dll")] private static extern bool GetCursorPos(out POINT point);
    [DllImport("user32.dll")] private static extern bool SetForegroundWindow(IntPtr window);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] private static extern bool PostMessageW(IntPtr window, uint message, IntPtr wParam, IntPtr lParam);
}
