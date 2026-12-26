// Start11Bind.cpp
// TrafficMonitor 插件：把任务栏窗口绑定到 Start11 开始按钮右侧，可设置向右偏移距离。
// 不修改主程序 exe，官方更新后插件仍然有效。
//
// 原理：
//   1. 插件通过 ITrafficMonitor::GetTaskbarWindowHwnd() 拿到任务栏窗口句柄；
//   2. 用 SetWindowSubclass 挂到该窗口，在 WM_WINDOWPOSCHANGING 里把 x 坐标
//      改写成「开始按钮右边缘 + 偏移」，所以主程序每次重新定位都会被纠正，
//      不会出现先跳到原位再被挪回来的闪动；
//   3. 后台线程每 300ms 兜底一次：窗口被重建时重新挂子类化、纠正位置、
//      并在 Start11 的 SDTaskbar 压到任务栏窗口上面时把它重新提上去。

#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <commctrl.h>
#include <stdio.h>
#include <stdarg.h>
#include <string>
#include <ole2.h>
#include <UIAutomation.h>
#include "PluginInterface.h"

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "uiautomationcore.lib")

#pragma warning(disable: 4505)   // 预留的子类化回调暂未调用

// ------------------------------------------------------------------ 日志

static HINSTANCE   g_hSelf = nullptr;
static volatile LONG g_logReady = 0;

static void TM_Log(const wchar_t* fmt, ...)
{
    static CRITICAL_SECTION cs;
    if (InterlockedCompareExchange(&g_logReady, 1, 0) == 0)
        InitializeCriticalSection(&cs);

    wchar_t msg[1024]{};
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(msg, _TRUNCATE, fmt, ap);
    va_end(ap);

    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(g_hSelf, path, MAX_PATH);
    wchar_t* p = wcsrchr(path, L'\\');
    if (p != nullptr) *(p + 1) = L'\0';
    wcscat_s(path, L"Start11Bind.log");

    EnterCriticalSection(&cs);
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"a, ccs=UTF-8") == 0 && f != nullptr)
    {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        fwprintf(f, L"[%02d:%02d:%02d.%03d] %s\n",
            st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, msg);
        fclose(f);
    }
    LeaveCriticalSection(&cs);
}

// ------------------------------------------------------------------ 全局状态

static ITrafficMonitor* g_app = nullptr;
static volatile LONG    g_bind = 1;          // 是否绑定开始按钮
static volatile LONG    g_side = 1;          // 1 = 开始按钮右侧，-1 = 左侧
static volatile LONG    g_offset = 0;        // -500~500，正数朝选定方向外移
static volatile LONG    g_dlgOpen = 0;       // 设置对话框是否打开（打开时用下面的预览值）
static volatile LONG    g_pvBind = 1;        // 预览：是否绑定
static volatile LONG    g_pvSide = 1;        // 预览：方向
static volatile LONG    g_pvOffset = 0;      // 预览：偏移
static HWND             g_hSubclassed = nullptr;
static volatile LONG    g_stop = 0;
static HANDLE           g_hThread = nullptr;
static HANDLE           g_hProbe = nullptr;
static std::wstring     g_iniPath;

// UI 临时状态
static bool g_uiBind = true;
static int  g_uiSide = 1;        // 1 = 右侧，-1 = 左侧
static int  g_uiOffset = 0;
static bool g_uiCommit = false;
static HWND g_hDlg = nullptr;
static bool g_inInit = false;   // WM_CREATE 期间屏蔽控件通知，避免初始化时触发预览

// 控件 ID
#define IDC_BIND    1001
#define IDC_EDIT    1002
#define IDC_TRACK   1003
#define IDC_OK      1004
#define IDC_CANCEL  1005
#define IDC_HINT    1006
#define IDC_SIDE    1007
#define IDC_DESC    1008

// ------------------------------------------------------------------ 配置读写

static std::wstring GetIniPath()
{
    if (!g_iniPath.empty())
        return g_iniPath;

    std::wstring dir;
    const wchar_t* d = nullptr;
    if (g_app != nullptr)
        d = g_app->GetPluginConfigDir();

    if (d != nullptr && d[0] != L'\0')
    {
        dir = d;
    }
    else
    {
        wchar_t buf[MAX_PATH]{};
        GetModuleFileNameW(nullptr, buf, MAX_PATH);
        wchar_t* p = wcsrchr(buf, L'\\');
        if (p != nullptr) *p = L'\0';
        dir = std::wstring(buf) + L"\\plugins\\";
    }

    CreateDirectoryW(dir.c_str(), nullptr);
    g_iniPath = dir + L"Start11Bind.ini";
    return g_iniPath;
}

static void LoadConfig()
{
    std::wstring p = GetIniPath();
    LONG bind = GetPrivateProfileIntW(L"general", L"bind", 1, p.c_str());
    LONG side = GetPrivateProfileIntW(L"general", L"side", 1, p.c_str());
    LONG off = GetPrivateProfileIntW(L"general", L"offset", 0, p.c_str());
    if (off < -500) off = -500;
    if (off > 500) off = 500;
    g_bind = bind ? 1 : 0;
    g_side = (side < 0) ? -1 : 1;
    g_offset = off;
}

static void SaveConfig()
{
    std::wstring p = GetIniPath();
    wchar_t buf[32];
    wsprintfW(buf, L"%d", (int)g_bind);
    WritePrivateProfileStringW(L"general", L"bind", buf, p.c_str());
    wsprintfW(buf, L"%d", (int)g_side);
    WritePrivateProfileStringW(L"general", L"side", buf, p.c_str());
    wsprintfW(buf, L"%d", (int)g_offset);
    WritePrivateProfileStringW(L"general", L"offset", buf, p.c_str());
}

// ------------------------------------------------------------------ Start11 定位

// Start11 接管任务栏绘制时，会有一个标题以 "SDTaskbar" 开头的可见子窗口，
// 它和任务栏窗口是同一个父窗口（Shell_TrayWnd）下的同级窗口，
// 它的左边缘就是开始按钮的右边缘。
// Start11 接管任务栏绘制时，会有一个标题以 "SDTaskbar" 开头的可见窗口，
// 它的左边缘就是开始按钮的右边缘。
static BOOL CALLBACK EnumSdProc(HWND h, LPARAM lp)
{
    wchar_t t[128]{};
    GetWindowTextW(h, t, 128);
    if (_wcsnicmp(t, L"SDTaskbar", 9) == 0 && IsWindowVisible(h))
    {
        *(HWND*)lp = h;
        return FALSE;
    }
    return TRUE;
}

static HWND FindSDTaskbar(HWND hTray)
{
    static HWND cached = nullptr;
    if (cached != nullptr && IsWindow(cached) && IsWindowVisible(cached))
        return cached;

    cached = nullptr;
    if (hTray != nullptr && IsWindow(hTray))
        EnumChildWindows(hTray, EnumSdProc, (LPARAM)&cached);

    // 兜底：整屏找
    if (cached == nullptr)
    {
        HWND layer = FindWindowW(L"Shell_TrayWnd", nullptr);
        if (layer != nullptr && layer != hTray)
            EnumChildWindows(layer, EnumSdProc, (LPARAM)&cached);
    }
    return cached;
}

// 真正的任务栏窗口（Shell_TrayWnd）。
// 注意：TrafficMonitor 的任务栏窗口是顶层 WS_POPUP（owner 是隐藏的主窗口），
// GetParent/GetAncestor 拿到的是那个主窗口，不是任务栏，必须显式找 Shell_TrayWnd。
static HWND GetTrayWindow()
{
    HWND h = FindWindowW(L"Shell_TrayWnd", nullptr);
    return (h != nullptr && IsWindow(h)) ? h : nullptr;
}

// 开始按钮右边缘（相对任务栏左上角，物理像素）
static int GetAnchor(HWND hTray, HWND hSD, const RECT& rcTray)
{
    int trayW = rcTray.right - rcTray.left;
    if (trayW <= 0) return -1;

    if (hSD != nullptr && IsWindow(hSD))
    {
        RECT r{};
        GetWindowRect(hSD, &r);
        int pos = r.left - rcTray.left;
        if (pos > 0 && pos < trayW)
            return pos;
    }

    HWND hStart = FindWindowExW(hTray, nullptr, L"Start", nullptr);
    if (hStart != nullptr)
    {
        RECT r{};
        GetWindowRect(hStart, &r);
        int pos = r.right - rcTray.left;
        if (pos > 0 && pos < trayW)
            return pos;
    }
    return -1;
}

// 任务栏窗口的 DPI（避免依赖插件接口里的 GetDPI）
static int TaskbarDpi(HWND hTb)
{
    typedef UINT(WINAPI* PFN_GDFW)(HWND);
    static PFN_GDFW pfn = nullptr;
    static bool tried = false;
    if (!tried)
    {
        tried = true;
        HMODULE u = GetModuleHandleW(L"user32.dll");
        if (u != nullptr)
            pfn = (PFN_GDFW)(void*)GetProcAddress(u, "GetDpiForWindow");
    }
    if (pfn != nullptr)
    {
        UINT d = pfn(hTb);
        if (d >= 96) return (int)d;
    }
    HDC dc = GetDC(nullptr);
    int d2 = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc) ReleaseDC(nullptr, dc);
    return d2 >= 96 ? d2 : 96;
}

// 偏移量按任务栏窗口的 DPI 放大
static int ScaledOffset(HWND hTb, int offset)
{
    return MulDiv(offset, TaskbarDpi(hTb), 96);
}

// 开始按钮右边缘（屏幕物理坐标）。任务栏图标一居中，SDTaskbar 的左边缘就不在
// 开始按钮旁边了，只有 UI 自动化拿到的位置会跟着按钮走，所以这里缓存 UIA 的结果。
//
// 注意：UIA 是跨进程调用，一次 FindAll 会把整条任务栏的控件树都拉一遍，
// 曾经每秒做一次，结果把 explorer 拖到反复崩溃（外壳重启 4 次）。因此改成
// 单独线程 + 只找一次元素 + 之后只读它的矩形，2 秒一次。
static volatile LONG g_startRight = 0;

static IUIAutomationElement* FindStartButtonElem(IUIAutomation* pUIA, IUIAutomationElement* pRoot)
{
    const wchar_t* names[2] = { L"开始", L"Start" };
    for (int i = 0; i < 2; ++i)
    {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_BSTR;
        v.bstrVal = SysAllocString(names[i]);

        IUIAutomationCondition* pCond = nullptr;
        IUIAutomationElement* pElem = nullptr;
        if (v.bstrVal != nullptr &&
            SUCCEEDED(pUIA->CreatePropertyCondition(UIA_NamePropertyId, v, &pCond)) && pCond != nullptr)
        {
            pRoot->FindFirst(TreeScope_Descendants, pCond, &pElem);
            pCond->Release();
        }
        VariantClear(&v);
        if (pElem != nullptr)
            return pElem;
    }
    return nullptr;
}

static DWORD WINAPI ProbeThread(LPVOID)
{
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)))
        return 0;

    IUIAutomation* pUIA = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&pUIA))) || pUIA == nullptr)
    {
        CoUninitialize();
        return 0;
    }

    IUIAutomationElement* pRoot = nullptr;
    IUIAutomationElement* pStart = nullptr;
    int failCount = 0;

    while (!g_stop)
    {
        __try
        {
            HWND hTray = FindWindowW(L"Shell_TrayWnd", nullptr);
            if (hTray == nullptr)
            {
                Sleep(1000);
                continue;
            }

            if (pRoot == nullptr)
                pUIA->ElementFromHandle(hTray, &pRoot);
            if (pRoot != nullptr && pStart == nullptr)
                pStart = FindStartButtonElem(pUIA, pRoot);

            if (pStart != nullptr)
            {
                RECT r{};
                if (SUCCEEDED(pStart->get_CurrentBoundingRectangle(&r)) && r.right > r.left)
                {
                    failCount = 0;
                    LONG old = InterlockedExchange(&g_startRight, r.right);
                    if (old != r.right)
                        TM_Log(L"开始按钮右边缘 %d -> %d（rect %d..%d）", old, r.right, r.left, r.right);
                }
                else
                {
                    // 资源管理器重启过，元素失效：整组丢掉，下一轮重建
                    pStart->Release();
                    pStart = nullptr;
                    pRoot->Release();
                    pRoot = nullptr;
                    if (failCount++ < 3)
                        TM_Log(L"开始按钮元素失效，稍后重建");
                }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            // UIA 客户端出问题（资源管理器崩溃/重启的瞬间）时别把主程序拖下水
            if (pStart != nullptr) { pStart->Release(); pStart = nullptr; }
            if (pRoot != nullptr) { pRoot->Release(); pRoot = nullptr; }
            TM_Log(L"探测线程捕获异常 0x%08X，2 秒后重试", GetExceptionCode());
            Sleep(2000);
        }
        Sleep(2000);
    }

    if (pStart != nullptr) pStart->Release();
    if (pRoot != nullptr) pRoot->Release();
    pUIA->Release();
    CoUninitialize();
    return 0;
}

// 任务栏窗口左边缘应该落在哪（屏幕物理坐标）；定位不可用时返回 INT_MIN
static int CalcTargetX(HWND hTb, int side, int offset)
{
    HWND hTray = GetTrayWindow();
    if (hTray == nullptr)
        return INT_MIN;

    RECT rcTray{};
    GetWindowRect(hTray, &rcTray);
    HWND hSD = FindSDTaskbar(hTray);
    int anchor = GetAnchor(hTray, hSD, rcTray);
    if (anchor < 0)
        return INT_MIN;

    RECT rcNow{};
    GetWindowRect(hTb, &rcNow);
    int w = rcNow.right - rcNow.left;

    // 正常情况下 SDTaskbar 左边缘就是开始按钮右边缘（更精确，用鼠标悬停也不会抖）；
    // 图标居中/右对齐之后两者差得远，这时改用 UI 自动化拿到的那条边
    int sdLeft = rcTray.left + anchor;
    int uiaRight = (int)g_startRight;
    int rightEdge = sdLeft;
    if (uiaRight > 0 && abs(uiaRight - sdLeft) > 5)
        rightEdge = uiaRight;

    int off = ScaledOffset(hTb, offset);
    if (side >= 0)
        return rightEdge + off;

    // 左侧：窗口右边缘贴开始按钮左边缘。开始按钮宽度按 Win11 标准的 48 逻辑像素算
    int btnW = MulDiv(48, TaskbarDpi(hTb), 96);
    if (btnW < 8) btnW = 8;
    return rightEdge - btnW - w - off;
}

// 把任务栏窗口挪到目标位置（只改 x，不改尺寸和 y）
// side: 1 = 贴在开始按钮右侧（窗口左边缘对齐开始按钮右边缘）
//       -1 = 贴在开始按钮左侧（窗口右边缘对齐开始按钮左边缘）
// offset: -500~500，正数朝选定方向外侧移动（右侧往右、左侧往左），负数往回收
static void ApplyPos(HWND hTb, int side, int offset)
{
    if (hTb == nullptr || !IsWindow(hTb))
        return;

    HWND hTray = GetTrayWindow();
    if (hTray == nullptr)
    {
        static int c0 = 0;
        if (c0++ < 3) TM_Log(L"ApplyPos: 找不到 Shell_TrayWnd");
        return;
    }

    RECT rcNow{};
    GetWindowRect(hTb, &rcNow);

    int targetX = CalcTargetX(hTb, side, offset);
    if (targetX == INT_MIN)
    {
        static int c1 = 0;
        if (c1++ < 3) TM_Log(L"ApplyPos: 定位不可用（hTray=%p）", hTray);
        return;
    }

    if (rcNow.left == targetX)
        return;

    // 任务栏窗口挂在 Shell_TrayWnd 下，SetWindowPos 用的是父窗口客户区坐标，
    // 必须把屏幕坐标转成客户区坐标（y 尤其明显：屏幕 2100 -> 客户区 12）
    POINT pt{ targetX, rcNow.top };
    ScreenToClient(hTray, &pt);
    BOOL ok = SetWindowPos(hTb, nullptr, pt.x, pt.y, 0, 0,
        SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);

    static int lastTarget = -1;
    if (lastTarget != targetX)
    {
        lastTarget = targetX;
        TM_Log(L"ApplyPos: side=%d 开始按钮右=%d 偏移=%d -> 目标x=%d 原x=%d SetWindowPos=%d",
               side, (int)g_startRight, ScaledOffset(hTb, offset), targetX, rcNow.left, ok);
    }
}

// 任务栏一刷新，SDTaskbar 就会被提到任务栏窗口前面把整个窗口盖住，
// 表现为「任务栏上显示的信息突然消失」。这里发现被压住就重新插回它上面。
static void KeepAbove(HWND hTb)
{
    if (hTb == nullptr || !IsWindow(hTb))
        return;
    HWND hTray = GetTrayWindow();
    if (hTray == nullptr)
        return;
    HWND hSD = FindSDTaskbar(hTray);
    if (hSD == nullptr)
        return;

    bool covered = false;
    HWND w = GetWindow(hTb, GW_HWNDPREV);
    for (int i = 0; w != nullptr && i < 64; ++i)
    {
        if (w == hSD) { covered = true; break; }
        w = GetWindow(w, GW_HWNDPREV);
    }
    if (!covered)
        return;

    // 限流：最多每 3 秒提 5 次，避免和 Start11 反复抢层拖慢资源管理器
    static DWORD burstTick = 0;
    static int burstCnt = 0;
    DWORD now = GetTickCount();
    if (now - burstTick > 3000)
    {
        burstTick = now;
        burstCnt = 0;
    }
    if (burstCnt >= 5)
        return;
    ++burstCnt;

    HWND insertAfter = GetWindow(hSD, GW_HWNDPREV);
    SetWindowPos(hTb, insertAfter, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

// ------------------------------------------------------------------ 子类化

static LRESULT CALLBACK TBProc(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp,
                               UINT_PTR id, DWORD_PTR ref)
{
    if (msg == WM_WINDOWPOSCHANGING && g_bind)
    {
        WINDOWPOS* p = (WINDOWPOS*)lp;
        if (p != nullptr && !(p->flags & SWP_NOMOVE))
        {
            int t = CalcTargetX(hWnd, (int)g_side, (int)g_offset);
            if (t != INT_MIN)
                p->x = t;
        }
    }
    else if (msg == WM_NCDESTROY)
    {
        RemoveWindowSubclass(hWnd, TBProc, 1);
    }
    return DefSubclassProc(hWnd, msg, wp, lp);
}

// ------------------------------------------------------------------ 后台线程

static ITMPlugin::OptionReturn ShowOptionsDlg(HWND hParent);

// 直接按窗口结构自己找任务栏窗口（不依赖插件接口的虚表顺序）
static HWND FindTaskbarWindowByShell()
{
    // 缓存一下：带标题匹配的 FindWindowEx 也要跨进程读窗口标题，
    // 每 200 毫秒打一次没必要，句柄失效了再重找
    static HWND cached = nullptr;
    if (cached != nullptr && IsWindow(cached))
        return cached;
    cached = nullptr;

    HWND hTray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (hTray == nullptr)
        return nullptr;

    HWND h = FindWindowExW(hTray, nullptr, L"#32770", L"TrafficMonitorTaskbarWindow");
    if (h != nullptr)
    {
        cached = h;
        return h;
    }

    h = nullptr;
    while ((h = FindWindowExW(hTray, h, L"#32770", nullptr)) != nullptr)
    {
        wchar_t t[256]{};
        GetWindowTextW(h, t, 256);
        if (wcsncmp(t, L"TrafficMonitorTaskbarWindow", 27) == 0)
        {
            cached = h;
            return h;
        }
    }
    return nullptr;
}

// 循环体单独一个函数：里面只用 POD，好挂 SEH。
// 插件线程一旦抛访问冲突，整个 TrafficMonitor 就跟着崩（16:24 那次 0xC0000005），
// 所以这里把每轮操作兜住：出异常就记一笔、扔掉缓存的窗口句柄，接着跑。
static DWORD WINAPI WorkerLoop()
{
    HWND lastTb = nullptr;
    int  lastSource = -1;
    int  tick = 0;
    int  crashCount = 0;

    while (!g_stop)
    {
        __try
        {
            int source = 0;
            HWND hTb = FindTaskbarWindowByShell();
            if (hTb != nullptr)
            {
                source = 1;
            }
            else if (g_app != nullptr)
            {
                hTb = (HWND)g_app->GetTaskbarWindowHwnd();
                if (hTb != nullptr) source = 2;
            }

            if (hTb != lastTb || source != lastSource)
            {
                TM_Log(L"任务栏窗口 %p -> %p（来源 %d: 1=自找 2=接口）", lastTb, hTb, source);
                lastTb = hTb;
                lastSource = source;
            }

            if (hTb != nullptr && IsWindow(hTb))
            {
                // 对话框打开时用对话框里的预览值，关掉后回到已保存的值
                int bind = g_dlgOpen ? (int)g_pvBind : (int)g_bind;
                int side = g_dlgOpen ? (int)g_pvSide : (int)g_side;
                int off = g_dlgOpen ? (int)g_pvOffset : (int)g_offset;
                if (bind)
                    ApplyPos(hTb, side, off);

                // 检查有没有被 SDTaskbar 压住没那么急，隔一轮做一次就够，
                // 少往资源管理器里塞跨进程调用（外壳崩过，能省就省）
                if ((tick % 2) == 0)
                    KeepAbove(hTb);
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            if (crashCount++ < 5)
                TM_Log(L"Worker 捕获异常 0x%08X，重新找窗口后继续", GetExceptionCode());
            lastTb = nullptr;
            lastSource = -1;
            Sleep(1000);
        }

        ++tick;
        Sleep(200);
    }
    return 0;
}

static DWORD WINAPI Worker(LPVOID)
{
    // 关键：必须等 OnInitialize 返回、主程序初始化完再开始找窗口。
    // 否则本线程会在插件加载期间向本进程的窗口发同步消息，
    // 而主线程正阻塞在插件加载里等 OnInitialize 返回 —— 双方互等直接死锁。
    Sleep(2500);

    LoadConfig();
    TM_Log(L"Worker 启动 bind=%d side=%d offset=%d ini=%s",
           (int)g_bind, (int)g_side, (int)g_offset, GetIniPath().c_str());

    WorkerLoop();

    TM_Log(L"Worker 退出");
    return 0;
}

// ------------------------------------------------------------------ 设置对话框

static void PreviewApply()
{
    // 只更新预览数值，真正的挪窗由后台线程做。
    // 绝对不能在这里碰资源管理器的窗口（EnumChildWindows / GetWindowText 跨进程是同步消息，
    // 主线程一旦阻塞就会被判成卡死）。
    g_pvBind = g_uiBind ? 1 : 0;
    g_pvSide = g_uiSide;
    g_pvOffset = g_uiOffset;
}

static void CenterToParent(HWND hWnd, HWND hParent)
{
    RECT rc{}, rcParent{};
    GetWindowRect(hWnd, &rc);
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    RECT work{};
    if (hParent != nullptr && IsWindow(hParent))
    {
        GetWindowRect(hParent, &rcParent);
        work = rcParent;
    }
    else
    {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    }
    int x = work.left + ((work.right - work.left) - w) / 2;
    int y = work.top + ((work.bottom - work.top) - h) / 2;
    SetWindowPos(hWnd, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

static void CreateCtl(HWND hParent, const wchar_t* cls, const wchar_t* text, DWORD style,
                      int x, int y, int w, int h, int id, HFONT font)
{
    HWND hCtl = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style,
        x, y, w, h, hParent, (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
    if (hCtl != nullptr && font != nullptr)
        SendMessageW(hCtl, WM_SETFONT, (WPARAM)font, TRUE);
}

// 随滑块/方向变化的那行说明文字
static void UpdateDesc(HWND hWnd)
{
    wchar_t buf[160];
    const wchar_t* dir = (g_uiSide > 0) ? L"右侧" : L"左侧";
    if (g_uiOffset == 0)
        wsprintfW(buf, L"紧贴开始按钮%s（不偏移）", dir);
    else if (g_uiOffset > 0)
        wsprintfW(buf, L"从开始按钮%s向外 %d 像素", dir, g_uiOffset);
    else
        wsprintfW(buf, L"从开始按钮%s向回收 %d 像素", dir, -g_uiOffset);
    SetDlgItemTextW(hWnd, IDC_DESC, buf);
}

static LRESULT CALLBACK DlgWndProc(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_CREATE:
    {
        g_inInit = true;
        HFONT font = CreateFontW(-12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
            DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");

        // 第一行：启用开关 + 绑到开始按钮哪一侧
        CreateCtl(hWnd, L"BUTTON", L"把任务栏窗口绑定到 Start11 开始按钮",
            BS_AUTOCHECKBOX, 16, 15, 250, 22, IDC_BIND, font);

        HWND hSide = CreateWindowExW(0, L"COMBOBOX", L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL,
            272, 12, 92, 200, hWnd, (HMENU)(INT_PTR)IDC_SIDE,
            GetModuleHandleW(nullptr), nullptr);
        if (hSide != nullptr)
        {
            SendMessageW(hSide, CB_ADDSTRING, 0, (LPARAM)L"右侧");
            SendMessageW(hSide, CB_ADDSTRING, 0, (LPARAM)L"左侧");
            SendMessageW(hSide, CB_SETCURSEL, (g_uiSide > 0) ? 0 : 1, 0);
            SendMessageW(hSide, WM_SETFONT, (WPARAM)font, TRUE);
        }

        // 第二行：偏移数值 + 跟着变化的说明
        CreateCtl(hWnd, L"STATIC", L"偏移：", 0, 16, 52, 40, 20, 0, font);
        CreateCtl(hWnd, L"EDIT", L"", WS_BORDER | ES_RIGHT | ES_CENTER,
            58, 48, 60, 24, IDC_EDIT, font);
        CreateCtl(hWnd, L"STATIC", L"", 0, 126, 52, 240, 20, IDC_DESC, font);

        // 第三行：滑块，0 居中，左右各 500（内部用 0~1000 表示 -500~500）
        HWND hTrack = CreateWindowExW(0, TRACKBAR_CLASSW, L"",
            WS_CHILD | WS_VISIBLE | TBS_HORZ | TBS_AUTOTICKS,
            16, 84, 348, 34, hWnd, (HMENU)(INT_PTR)IDC_TRACK,
            GetModuleHandleW(nullptr), nullptr);
        if (hTrack != nullptr)
        {
            SendMessageW(hTrack, TBM_SETRANGE, TRUE, MAKELPARAM(0, 1000));
            SendMessageW(hTrack, TBM_SETTICFREQ, 200, 0);
            SendMessageW(hTrack, TBM_SETPOS, TRUE, g_uiOffset + 500);
            SendMessageW(hTrack, TBM_SETPAGESIZE, 0, 40);
            SendMessageW(hTrack, WM_SETFONT, (WPARAM)font, TRUE);
        }

        CreateCtl(hWnd, L"STATIC",
            L"默认 0 紧贴开始按钮；往外拖是离开，往回收是靠近，范围 ±500 像素",
            0, 16, 126, 348, 40, IDC_HINT, font);

        CreateCtl(hWnd, L"BUTTON", L"确定", BS_DEFPUSHBUTTON, 194, 168, 72, 28, IDC_OK, font);
        CreateCtl(hWnd, L"BUTTON", L"取消", WS_TABSTOP, 274, 168, 72, 28, IDC_CANCEL, font);

        wchar_t b[16];
        wsprintfW(b, L"%d", g_uiOffset);
        SetDlgItemTextW(hWnd, IDC_EDIT, b);
        SendDlgItemMessageW(hWnd, IDC_BIND, BM_SETCHECK, g_uiBind ? BST_CHECKED : BST_UNCHECKED, 0);
        UpdateDesc(hWnd);
        g_inInit = false;
        return 0;
    }
    case WM_COMMAND:
        if (g_inInit)
            break;
        switch (LOWORD(wp))
        {
        case IDC_BIND:
            g_uiBind = (SendDlgItemMessageW(hWnd, IDC_BIND, BM_GETCHECK, 0, 0) == BST_CHECKED);
            PreviewApply();
            return 0;
        case IDC_SIDE:
            if (HIWORD(wp) == CBN_SELCHANGE)
            {
                g_uiSide = (SendDlgItemMessageW(hWnd, IDC_SIDE, CB_GETCURSEL, 0, 0) == 1) ? -1 : 1;
                UpdateDesc(hWnd);
                PreviewApply();
            }
            return 0;
        case IDC_EDIT:
            if (HIWORD(wp) == EN_CHANGE)
            {
                wchar_t b[16]{};
                GetDlgItemTextW(hWnd, IDC_EDIT, b, 16);
                int v = _wtoi(b);
                if (v < -500) v = -500;
                if (v > 500) v = 500;
                g_uiOffset = v;
                SendDlgItemMessageW(hWnd, IDC_TRACK, TBM_SETPOS, TRUE, v + 500);
                UpdateDesc(hWnd);
                PreviewApply();
            }
            return 0;
        case IDC_OK:
            g_uiCommit = true;
            DestroyWindow(hWnd);
            return 0;
        case IDC_CANCEL:
            g_uiCommit = false;
            DestroyWindow(hWnd);
            return 0;
        }
        break;
    case WM_HSCROLL:
    {
        HWND hTrack = GetDlgItem(hWnd, IDC_TRACK);
        if ((HWND)lp == hTrack)
        {
            int v = (int)SendMessageW(hTrack, TBM_GETPOS, 0, 0) - 500;
            g_uiOffset = v;
            wchar_t b[16];
            wsprintfW(b, L"%d", v);
            SetDlgItemTextW(hWnd, IDC_EDIT, b);
            UpdateDesc(hWnd);
            PreviewApply();
        }
        return 0;
    }
    case WM_CLOSE:
        g_uiCommit = false;
        DestroyWindow(hWnd);
        return 0;
    case WM_DESTROY:
        g_hDlg = nullptr;
        return 0;
    }
    return DefWindowProcW(hWnd, msg, wp, lp);
}

static ITMPlugin::OptionReturn ShowOptionsDlg(HWND hParent)
{
    static bool registered = false;
    if (!registered)
    {
        TM_Log(L"ShowOptionsDlg: 开始注册窗口类");
        INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_BAR_CLASSES | ICC_STANDARD_CLASSES };
        InitCommonControlsEx(&icc);
        TM_Log(L"ShowOptionsDlg: InitCommonControlsEx 完成");

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DlgWndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"Start11BindDlgWnd";
        RegisterClassExW(&wc);
        registered = true;
        TM_Log(L"ShowOptionsDlg: RegisterClassEx 完成");
    }

    g_uiBind = (g_bind != 0);
    g_uiSide = (g_side < 0) ? -1 : 1;
    g_uiOffset = (int)g_offset;
    g_uiCommit = false;
    g_pvBind = g_bind;
    g_pvSide = g_side;
    g_pvOffset = g_offset;

    // 客户区 380x210，加上标题栏边框算出整窗尺寸
    RECT rc{ 0, 0, 380, 210 };
    AdjustWindowRectEx(&rc, WS_POPUP | WS_CAPTION | WS_SYSMENU, FALSE, WS_EX_DLGMODALFRAME);
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;
    TM_Log(L"ShowOptionsDlg: 整窗尺寸 %dx%d", w, h);

    // 坐标必须明确给：WS_POPUP 窗口用 CW_USEDEFAULT 会导致窗口不可见
    int x = 200, y = 200;
    RECT rp{};
    if (hParent != nullptr && IsWindow(hParent) && GetWindowRect(hParent, &rp))
    {
        x = rp.left + ((rp.right - rp.left) - w) / 2;
        y = rp.top + ((rp.bottom - rp.top) - h) / 2;
    }
    else
    {
        POINT pt{};
        GetCursorPos(&pt);
        HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{ sizeof(mi) };
        if (GetMonitorInfoW(mon, &mi))
        {
            x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - w) / 2;
            y = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - h) / 2;
        }
    }

    HWND hWnd = CreateWindowExW(WS_EX_DLGMODALFRAME, L"Start11BindDlgWnd",
        L"Start11 开始按钮绑定",
        WS_POPUP | WS_CAPTION | WS_SYSMENU,
        x, y, w, h,
        hParent, nullptr, GetModuleHandleW(nullptr), nullptr);
    TM_Log(L"ShowOptionsDlg: CreateWindowEx 返回 %p 错误码=%lu", hWnd, hWnd ? 0UL : GetLastError());
    if (hWnd == nullptr)
    {
        TM_Log(L"ShowOptionsDlg: CreateWindowEx 失败，错误码=%lu", GetLastError());
        return ITMPlugin::OR_OPTION_UNCHANGED;
    }

    g_hDlg = hWnd;
    g_dlgOpen = 1;
    ShowWindow(hWnd, SW_SHOW);
    UpdateWindow(hWnd);
    // 提到最前，避免被浏览器之类的窗口盖住看不见
    SetWindowPos(hWnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    BringWindowToTop(hWnd);
    SetForegroundWindow(hWnd);
    SetFocus(hWnd);
    TM_Log(L"ShowOptionsDlg: 对话框已创建 %p 位置 %d,%d 尺寸 %dx%d", hWnd, x, y, w, h);

    if (hParent != nullptr && IsWindow(hParent))
        EnableWindow(hParent, FALSE);

    // 标准模态消息循环：用 GetMessage 阻塞等消息，不能空转（会占满 CPU 像卡死）
    MSG msg;
    while (IsWindow(hWnd))
    {
        BOOL r = GetMessageW(&msg, nullptr, 0, 0);
        if (r == 0)
        {
            // 收到 WM_QUIT：回投给主程序，别把退出消息吞掉
            PostQuitMessage((int)msg.wParam);
            break;
        }
        if (r == -1)
            break;
        if (!IsDialogMessageW(hWnd, &msg))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (IsWindow(hWnd))
        DestroyWindow(hWnd);
    g_hDlg = nullptr;
    g_dlgOpen = 0;

    if (hParent != nullptr && IsWindow(hParent))
        EnableWindow(hParent, TRUE);

    // 真正的挪窗交给后台线程（下个循环就会按新值定位），这里不再碰任何窗口
    if (g_uiCommit)
    {
        g_bind = g_uiBind ? 1 : 0;
        g_side = (g_uiSide < 0) ? -1 : 1;
        g_offset = g_uiOffset;
        SaveConfig();
        TM_Log(L"ShowOptionsDlg: 已保存 bind=%d side=%d offset=%d",
               (int)g_bind, (int)g_side, (int)g_offset);
        return ITMPlugin::OR_OPTION_CHANGED;
    }

    TM_Log(L"ShowOptionsDlg: 已取消，沿用 bind=%d side=%d offset=%d",
           (int)g_bind, (int)g_side, (int)g_offset);
    return ITMPlugin::OR_OPTION_UNCHANGED;
}

// ------------------------------------------------------------------ 插件对象

class CPlugin : public ITMPlugin
{
public:
    IPluginItem* GetItem(int index) override
    {
        (void)index;
        return nullptr;
    }

    void DataRequired() override {}

    OptionReturn ShowOptionsDialog(void* hParent) override
    {
        return ShowOptionsDlg((HWND)hParent);
    }

    const wchar_t* GetInfo(PluginInfoIndex index) override
    {
        switch (index)
        {
        case TMI_NAME:        return L"Start11 开始按钮绑定";
        case TMI_DESCRIPTION: return L"把任务栏窗口绑定到 Start11 开始按钮左侧或右侧，可微调偏移量。不修改主程序，官方更新后仍然有效。";
        case TMI_AUTHOR:      return L"vuens";
        case TMI_COPYRIGHT:   return L"";
        case TMI_VERSION:     return L"1.1.0";
        case TMI_URL:         return L"https://github.com/zhongyang219/TrafficMonitor";
        default:              return L"";
        }
    }

    void OnInitialize(ITrafficMonitor* pApp) override
    {
        TM_Log(L"OnInitialize 被调用 pApp=%p", pApp);
        g_app = pApp;

        // 线程里用到的 ini 路径先建好（避免在多线程里第一次初始化）
        TM_Log(L"配置目录: %s", GetIniPath().c_str());

        LoadConfig();
        TM_Log(L"已读配置 bind=%d side=%d offset=%d",
               (int)g_bind, (int)g_side, (int)g_offset);

        if (g_hThread == nullptr)
        {
            g_stop = 0;
            g_hThread = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
            TM_Log(L"Worker 线程句柄=%p 错误码=%lu", g_hThread, g_hThread ? 0UL : GetLastError());
        }

        // 开始按钮位置单独一个线程去问 UIA（跨进程、可能卡，绝不放进主循环）
        if (g_hProbe == nullptr)
            g_hProbe = CreateThread(nullptr, 0, ProbeThread, nullptr, 0, nullptr);
    }

    void* GetPluginIcon() override
    {
        return nullptr;
    }
};

static CPlugin g_plugin;

extern "C" __declspec(dllexport) ITMPlugin* TMPluginGetInstance()
{
    return &g_plugin;
}

BOOL WINAPI DllMain(HINSTANCE hInst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_hSelf = hInst;
        DisableThreadLibraryCalls(hInst);
    }
    else if (reason == DLL_PROCESS_DETACH)
    {
        g_stop = 1;
    }
    return TRUE;
}
