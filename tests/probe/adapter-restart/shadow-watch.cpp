// SPDX-License-Identifier: MIT
#define _WIN32_WINNT 0x0a00
#include <windows.h>
#include <dwmapi.h>
#include <cstdio>

static void sample(HWND window, HWND background)
{
    RECT r;
    if (FAILED(DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r))))
        return;

    SYSTEMTIME t;
    GetLocalTime(&t);
    HWND active = GetForegroundWindow();
    DWORD pid = 0;
    GetWindowThreadProcessId(active, &pid);
    printf("%02u:%02u:%02u.%03u,%d,%d,%lu,%d,%u,%ld,%ld", t.wHour,t.wMinute,t.wSecond,
           t.wMilliseconds,GetSystemMetrics(SM_CXSCREEN),GetSystemMetrics(SM_CYSCREEN),
           pid,active == window,GetDpiForWindow(window),r.left,r.bottom);

    // Use a single narrow strip so all distances describe the same frame.
    const int x = (r.left+r.right)/2-12;
    HDC screen = GetDC(nullptr);
    HDC memory = CreateCompatibleDC(screen);
    HBITMAP bitmap = CreateCompatibleBitmap(screen,24,128);
    HGDIOBJ saved = SelectObject(memory,bitmap);
    bool valid = WindowFromPoint({x,r.bottom+126})==background &&
        BitBlt(memory,0,0,24,128,screen,x,r.bottom,SRCCOPY|CAPTUREBLT);
    const int points[] = {2,4,8,16,32,64,96,126};
    for (int y:points) {
        int total=0;
        if (valid) {
            for (int i=0;i<24;i++) {
                COLORREF c=GetPixel(memory,i,y-1);
                if (c==CLR_INVALID) { valid=false; break; }
                total+=GetRValue(c)+GetGValue(c)+GetBValue(c);
            }
        }
        printf(",%d",valid ? total/72 : -1);
    }
    puts("");
    SelectObject(memory,saved);
    DeleteObject(bitmap);
    DeleteDC(memory);
    ReleaseDC(nullptr,screen);
}

int main()
{
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    setvbuf(stdout,nullptr,_IONBF,0);
    WNDCLASSW wc={};
    wc.lpfnWndProc=DefWindowProcW;
    wc.hInstance=GetModuleHandle(nullptr);
    wc.hbrBackground=(HBRUSH)GetStockObject(WHITE_BRUSH);
    wc.lpszClassName=L"RecoveryShadow";
    if (!RegisterClassW(&wc)) return 1;
    int x=(GetSystemMetrics(SM_CXSCREEN)-820)/2;
    int y=(GetSystemMetrics(SM_CYSCREEN)-560)/2;
    HWND bg=CreateWindowExW(WS_EX_NOACTIVATE|WS_EX_TOPMOST|WS_EX_TOOLWINDOW,wc.lpszClassName,L"",
        WS_POPUP|WS_VISIBLE,x,y,820,560,nullptr,nullptr,wc.hInstance,nullptr);
    HWND w=CreateWindowExW(WS_EX_TOPMOST,wc.lpszClassName,L"Shadow test",WS_OVERLAPPEDWINDOW|WS_VISIBLE,
        x+130,y+130,560,260,bg,nullptr,wc.hInstance,nullptr);
    if (!bg || !w) return 2;
    puts("time,width,height,foregroundPid,active,dpi,left,bottom,d2,d4,d8,d16,d32,d64,d96,d126");
    ULONGLONG next=0,deadline=GetTickCount64()+140000;
    while (IsWindow(w) && GetTickCount64()<deadline && GetFileAttributesW(L"stop")==INVALID_FILE_ATTRIBUTES) {
        MSG m;
        while (PeekMessage(&m,nullptr,0,0,PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessage(&m);
        }
        if (GetTickCount64()>=next) {
            sample(w,bg);
            next=GetTickCount64()+200;
        }
        Sleep(15);
    }
    DestroyWindow(bg);
    return 0;
}
