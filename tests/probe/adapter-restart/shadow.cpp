#define _WIN32_WINNT 0x0a00
#include <windows.h>
#include <dwmapi.h>
#include <shlobj.h>
#include <cstdio>
#include <algorithm>

static void settle(DWORD ms)
{
    ULONGLONG end = GetTickCount64() + ms;
    do {
        MSG m;
        while (PeekMessage(&m, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessage(&m);
        }
        Sleep(10);
    } while (GetTickCount64() < end);
}

static bool measure(FILE *out, HWND target, const char *label)
{
    RECT r;
    DWORD pid;
    char cls[128] = {};
    GetWindowThreadProcessId(target, &pid);
    GetClassNameA(target, cls, sizeof(cls));
    int nc = -1;
    DwmGetWindowAttribute(target, DWMWA_NCRENDERING_ENABLED, &nc, sizeof(nc));
    fprintf(out, "%s class=%s pid=%lu dpi=%u NC=%d style=%08lx ex=%08lx\n",
            label, cls, pid, GetDpiForWindow(target), nc, GetWindowLongW(target,GWL_STYLE),
            GetWindowLongW(target,GWL_EXSTYLE));
    if (FAILED(DwmGetWindowAttribute(target, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r))) ||
        IsZoomed(target) || IsIconic(target)) {
        fprintf(out, "No usable frame bounds or window maximized/minimized.\n");
        return false;
    }
    int width = r.right - r.left, height = r.bottom - r.top;
    fprintf(out, "frame=%dx%d\n", width, height);
    HWND white = CreateWindowExW(WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW, L"ShadowBackdrop", L"",
        WS_POPUP, r.left-150, r.top-150, width+300, height+300, nullptr,nullptr,GetModuleHandle(nullptr),nullptr);
    if (!white) return false;
    SetWindowPos(white, target, 0,0,0,0, SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE|SWP_SHOWWINDOW);
    UpdateWindow(white);
    settle(700);
    RECT now;
    bool valid = GetForegroundWindow()==target &&
        SUCCEEDED(DwmGetWindowAttribute(target,DWMWA_EXTENDED_FRAME_BOUNDS,&now,sizeof(now))) &&
        EqualRect(&now,&r);
    fprintf(out, "activeAndStable=%d\n",valid);
    HDC screen=GetDC(nullptr);
    // The visible frame excludes the invisible resize margin. Sample away from rounded corners.
    for (int side=0; side<3; ++side) {
        fprintf(out, "%s brightness (distance px=value)",side==0?"bottom":side==1?"right":"left");
        for (int d : {2,4,8,16,24,32,48,64,96,128}) {
            int lum[9], n=0;
            for(int j=0;j<9;j++) {
                POINT pt = {side==0 ? r.left+width*(j+6)/20 : side==1 ? r.right+d-1 : r.left-d,
                            side==0 ? r.bottom+d-1 : r.top+height*(j+6)/20};
                if (!MonitorFromPoint(pt,MONITOR_DEFAULTTONULL)) continue;
                COLORREF c=GetPixel(screen,pt.x,pt.y);
                if(c!=CLR_INVALID) lum[n++]=(GetRValue(c)+GetGValue(c)+GetBValue(c))/3;
            }
            if (n) std::nth_element(lum,lum+n/2,lum+n);
            fprintf(out," %d=%d",d,n?lum[n/2]:-1);
        }
        fputc('\n',out);
    }
    ReleaseDC(nullptr,screen);
    DestroyWindow(white);
    fflush(out);
    return valid;
}

int main()
{
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    wchar_t path[MAX_PATH];
    if(FAILED(SHGetFolderPathW(nullptr,CSIDL_DESKTOPDIRECTORY,nullptr,0,path))) return 1;
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t file[MAX_PATH+64];
    swprintf(file,MAX_PATH+64,L"%ls\\vgpu-shadow-%04u%02u%02u-%02u%02u%02u.txt",
             path,t.wYear,t.wMonth,t.wDay,t.wHour,t.wMinute,t.wSecond);
    FILE *out=_wfopen(file,L"w");
    if (!out) return 1;
    WNDCLASSW wc={};
    wc.hInstance=GetModuleHandle(nullptr);
    wc.lpfnWndProc=DefWindowProcW;
    wc.lpszClassName=L"ShadowBackdrop";
    wc.hbrBackground=(HBRUSH)GetStockObject(WHITE_BRUSH);
    if(!RegisterClassW(&wc)) return 1;
    BOOL composition=FALSE,shadow=FALSE;
    DwmIsCompositionEnabled(&composition);
    BOOL spi=SystemParametersInfoW(SPI_GETDROPSHADOW,0,&shadow,0);
    fprintf(out,"Composition=%d SPI_GETDROPSHADOW=%d\n",composition,spi?shadow:-1);
    HWND normal=CreateWindowW(wc.lpszClassName,L"Shadow control",WS_OVERLAPPEDWINDOW|WS_VISIBLE,
            (GetSystemMetrics(SM_CXSCREEN)-640)/2,(GetSystemMetrics(SM_CYSCREEN)-400)/2,
            640,400,nullptr,nullptr,wc.hInstance,nullptr);
    if(normal) {
        SetForegroundWindow(normal);
        settle(550);
        if(GetForegroundWindow()!=normal)
            puts("Click the Shadow control title bar now.");
        if(GetForegroundWindow()!=normal) settle(5000);
        measure(out,normal,"control");
        DestroyWindow(normal);
    }
    puts("Click the title bar of Replace or Skip Files now. Leave it active for 10 seconds.");
    settle(8000);
    HWND target=GetForegroundWindow();
    if(target) measure(out,target,"selected");
    fclose(out);
    puts("Finished. See vgpu-shadow-*.txt on the Desktop.");
    return 0;
}
