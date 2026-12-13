// SPDX-License-Identifier: MIT
#define _WIN32_WINNT 0x0a00
#include <windows.h>
#include <dwmapi.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <map>
#include <vector>
#include <algorithm>

struct Target {
    HWND window;
    DWORD pid;
    bool named;
    char cls[128];
    RECT bounds;
};

static std::map<HWND,DWORD> followed;
static std::vector<Target> targets;
static HWND foreground;

static BOOL CALLBACK collect(HWND w, LPARAM)
{
    if (!IsWindowVisible(w) || IsIconic(w)) return TRUE;
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(w,DWMWA_CLOAKED,&cloaked,sizeof(cloaked))) && cloaked) return TRUE;
    Target t{};
    t.window=w;
    GetWindowThreadProcessId(w,&t.pid);
    GetClassNameA(w,t.cls,sizeof(t.cls));
    WCHAR caption[128]={};
    GetWindowTextW(w,caption,128);
    t.named = wcsstr(caption,L"Replace or Skip") != nullptr;
    auto it=followed.find(w);
    if (w!=foreground && !t.named && strcmp(t.cls,"#32770") && strcmp(t.cls,"OperationStatusWindow")
        && (it==followed.end() || it->second!=t.pid)) return TRUE;
    if (FAILED(DwmGetWindowAttribute(w,DWMWA_EXTENDED_FRAME_BOUNDS,&t.bounds,sizeof(t.bounds))) &&
        !GetWindowRect(w,&t.bounds)) return TRUE;
    RECT r=t.bounds;
    if (r.right-r.left<80 || r.bottom-r.top<60) return TRUE;
    for (char &c:t.cls) if (c==',' || c=='\r' || c=='\n') c='_';
    followed[w]=t.pid;
    targets.push_back(t);
    return TRUE;
}

static HWND root(int x,int y)
{
    return GetAncestor(WindowFromPoint({x,y}),GA_ROOT);
}

static void record(const Target &t, const SYSTEMTIME &time, HDC screen, HDC dc, const DWORD *pixels)
{
    RECT r=t.bounds;
    int nc=-1;
    DwmGetWindowAttribute(t.window,DWMWA_NCRENDERING_ENABLED,&nc,sizeof(nc));
    GUITHREADINFO gui={};
    gui.cbSize=sizeof(gui);
    DWORD thread=GetWindowThreadProcessId(t.window,nullptr);
    BOOL info=thread && GetGUIThreadInfo(thread,&gui);
    DWORD fgpid=0;
    GetWindowThreadProcessId(foreground,&fgpid);
    printf("%02u:%02u:%02u.%03u,%d,%d,%p,%lu,%s,%d,%p,%lu,%d,%d,%d,%d,%u,%ld,%ld,%ld,%ld",
        time.wHour,time.wMinute,time.wSecond,time.wMilliseconds,
        GetSystemMetrics(SM_CXSCREEN),GetSystemMetrics(SM_CYSCREEN),t.window,t.pid,t.cls,t.named,
        foreground,fgpid,foreground==t.window,info?gui.hwndActive==t.window:-1,
        info?GetAncestor(gui.hwndFocus,GA_ROOT)==t.window:-1,nc,GetDpiForWindow(t.window),
        r.left,r.top,r.right,r.bottom);
    // Median luminance across a narrow strip limits the effect of background detail.
    // Save only the profiles and the underlying window identity, never screen contents.
    const int d[]={2,4,8,12,16,24,32,48,64,80,96,126};
    for(int edge=0;edge<3;edge++) {
        int cx=(r.left+r.right)/2,cy=(r.top+r.bottom)/2;
        int x=edge==0?cx-12:edge==1?r.left-128:r.right;
        int y=edge==0?r.bottom:cy-12;
        bool exposed=root(edge==0?cx:edge==1?r.left+10:r.right-10,edge==0?r.bottom-10:cy)==t.window;
        HWND farWindow=root(edge==0?cx:edge==1?r.left-124:r.right+123,edge==0?r.bottom+123:cy);
        printf(",%d,%p",exposed,farWindow);
        bool ok=exposed && screen && MonitorFromPoint({x,y},MONITOR_DEFAULTTONULL) &&
            MonitorFromPoint({x+(edge?127:23),y+(edge?23:127)},MONITOR_DEFAULTTONULL) &&
            BitBlt(dc,0,0,edge?128:24,edge?24:128,screen,x,y,SRCCOPY|CAPTUREBLT);
        if(ok) GdiFlush();
        for(int dist:d) {
            if (!ok) { printf(",-1"); continue; }
            int samples[24];
            for(int j=0;j<24;j++) {
                DWORD c=pixels[edge?j*128+(edge==1?128-dist:dist-1):(dist-1)*128+j];
                samples[j]=(int)(((c&255)*29+((c>>8)&255)*150+((c>>16)&255)*77)>>8);
            }
            std::nth_element(samples,samples+12,samples+24);
            printf(",%d",samples[12]);
        }
    }
    puts("");
}

int main(int argc,char **argv)
{
    if(argc!=2) return 1;
    HANDLE parent=OpenProcess(SYNCHRONIZE,FALSE,strtoul(argv[1],nullptr,10));
    if(!parent) return 2;
    if (!freopen("dialog.csv","w",stdout)) return 4;
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    BITMAPINFO bi={};
    bi.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth=128;
    bi.bmiHeader.biHeight=-128;
    bi.bmiHeader.biPlanes=1;
    bi.bmiHeader.biBitCount=32;
    void *pixels=nullptr;
    HBITMAP dib=CreateDIBSection(nullptr,&bi,DIB_RGB_COLORS,&pixels,nullptr,0);
    if (!dib || !pixels) return 3;
    printf("time,width,height,hwnd,pid,class,replaceOrSkip,foreground,fgpid,isForeground,threadActive,threadFocus,nc,dpi,left,top,right,bottom");
    for(const char *side:{"bottom","left","right"}) {
        printf(",%sVisible,%sBehind",side,side);
        for(int dist:{2,4,8,12,16,24,32,48,64,80,96,126}) printf(",%s%d",side,dist);
    }
    puts("");
    while(WaitForSingleObject(parent,0)==WAIT_TIMEOUT && GetFileAttributesW(L"stop")==INVALID_FILE_ATTRIBUTES) {
        SYSTEMTIME time;
        GetLocalTime(&time);
        targets.clear();
        foreground=GetForegroundWindow();
        EnumWindows(collect,0);
        HDC screen=GetDC(nullptr);
        HDC dc=CreateCompatibleDC(screen);
        HGDIOBJ old=dc ? SelectObject(dc,dib) : nullptr;
        for(const auto &t:targets) record(t,time,old?screen:nullptr,dc,(const DWORD*)pixels);
        if (old) SelectObject(dc,old);
        if (dc) DeleteDC(dc);
        if(screen) ReleaseDC(nullptr,screen);
        if(targets.empty()) printf("%02u:%02u:%02u.%03u,%d,%d,0,0,no-window\n",time.wHour,time.wMinute,
            time.wSecond,time.wMilliseconds,GetSystemMetrics(SM_CXSCREEN),GetSystemMetrics(SM_CYSCREEN));
        fflush(stdout);
        Sleep(150);
    }
    DeleteObject(dib);
    CloseHandle(parent);
}
