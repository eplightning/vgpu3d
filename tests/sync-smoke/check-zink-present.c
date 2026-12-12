/* SPDX-License-Identifier: MIT */
#include <windows.h>
#include <GL/gl.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    WNDCLASSA wc = {.style = CS_OWNDC, .lpfnWndProc = DefWindowProcA,
                    .hInstance = GetModuleHandleA(NULL), .lpszClassName = "ZinkPresent"};
    if (!RegisterClassA(&wc))
        return 1;
    HWND window = CreateWindowA(wc.lpszClassName, "Zink presentation", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                90, 90, 960, 640, NULL, NULL, wc.hInstance, NULL);
    if (!window)
        return 1;
    HDC dc = GetDC(window);
    PIXELFORMATDESCRIPTOR desc = {.nSize = sizeof(desc), .nVersion = 1,
        .dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER,
        .iPixelType = PFD_TYPE_RGBA, .cColorBits = 32, .iLayerType = PFD_MAIN_PLANE};
    int format = ChoosePixelFormat(dc, &desc);
    if (!format || !SetPixelFormat(dc, format, &desc))
        return 1;
    HGLRC context = wglCreateContext(dc);
    if (!context || !wglMakeCurrent(dc, context))
        return 1;
    const char *renderer = (const char *)glGetString(GL_RENDERER);
    printf("GL renderer: %s\n", renderer ? renderer : "unknown");
    int zink = renderer && (strstr(renderer, "zink") || strstr(renderer, "Zink"));
    unsigned red = 0, blue = 0;
    HDC screen = GetDC(NULL);
    for (unsigned i = 0; i < 180; ++i) {
        MSG msg;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE))
            DispatchMessageA(&msg);
        int r = i % 60 < 30;
        glClearColor(r, 0, !r, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        if (!SwapBuffers(dc))
            return 1;
        Sleep(12);
        if (i % 30 == 24) {
            POINT pt = {420, 270};
            ClientToScreen(window, &pt);
            COLORREF color = GetPixel(screen, pt.x, pt.y);
            red += r && GetRValue(color) > 230 && GetBValue(color) < 25;
            blue += !r && GetBValue(color) > 230 && GetRValue(color) < 25;
        }
    }
    printf("Visible colors: red=%u blue=%u\n", red, blue);
    ReleaseDC(NULL, screen);
    wglMakeCurrent(NULL, NULL);
    wglDeleteContext(context);
    ReleaseDC(window, dc);
    DestroyWindow(window);
    return !zink || !red || !blue;
}
