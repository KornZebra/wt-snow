// =============================================================================
//  wt_snow.cpp  —  Windows Terminal (wt.exe) 专属悬浮雪花 Overlay + 复古控制台 UI
//
//  平台     : Windows 10 / 11  (x64)，Per-Monitor DPI Aware V2
//  编译器   : MSVC cl.exe，/MT 静态链接 CRT
//  图形     : 覆盖层 = GDI 32bpp DIB + 逐像素 alpha（UpdateLayeredWindow）
//             控制界面 = Dear ImGui 1.90.9 + Direct3D 11（third_party/imgui）
//
//  ---------------------------------------------------------------------------
//  核心设计
//  ---------------------------------------------------------------------------
//  1. 每个 WT 顶层主窗口绑定一个独立的 WS_EX_LAYERED 叠加窗口；
//     叠加窗口的 Z 序固定插在"该 WT 窗口紧邻上层"，不使用 HWND_TOPMOST，
//     因此其它窗口盖住 WT 时，雪花同步被遮挡（不会全局全屏飘雪）。
//  2. 叠加窗口带 WS_EX_TRANSPARENT | WS_EX_NOACTIVATE，
//     鼠标完全穿透且永不抢焦点，不影响终端输入、文字选择、快捷键。
//  3. 全部动效由宿主隐藏窗口的 SetTimer(33ms) 驱动，不创建任何线程。
//  4. 不 SetParent（WT 是 Desktop Bridge 容器窗口，子窗口方案会渲染异常）、
//     不注入、不 Hook、不修改 WT 本体、不依赖 WT VT 扩展。
//  5. 只绑定 WT 整个顶层窗口，不处理 Tab 级隔离（受 WT 渲染架构限制）。
//  6. 抗锯齿：32bpp DIB 逐像素 alpha + UpdateLayeredWindow(ULW_ALPHA)，
//     边缘用距离场解析覆盖率做 1px 羽化，外圈叠径向光晕。
//     色键（LWA_COLORKEY）只有全透明/全不透明两态，物理上无法产生半透明边缘，
//     故抗锯齿与色键方案互斥。
//  7. 控制界面是独立普通窗口（ImGui + DX11），默认隐藏只驻留托盘；
//     它与覆盖层完全解耦——覆盖层始终走 GDI，D3D 设备不参与雪花渲染。
//
//  ---------------------------------------------------------------------------
//  模块索引
//  ---------------------------------------------------------------------------
//    [1] 默认参数（宏）              [7] Overlay 生命周期：创建 / 同步 / 销毁
//    [2] 分层表面 RAII 封装          [8] 设置持久化 + 开机自启（注册表）
//    [3] 数据结构与全局状态          [9] 复古控制界面（ImGui + DX11）
//    [4] 数学 / 随机辅助             [10] 托盘 + 全局热键
//    [5] 雪花粒子 播种/更新/渲染     [11] 帧驱动（SetTimer 33ms）
//    [6] WT 窗口发现                 [12] 入口 / 消息循环 / 退出清理
// =============================================================================

#define _WIN32_WINNT 0x0A00
#define WINVER       0x0A00
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>
#include <shellapi.h>   // 托盘：Shell_NotifyIconW / NOTIFYICONDATAW
#include <mmsystem.h>   // timeBeginPeriod（老系统的高精度定时器兜底）
#include <d3d11.h>      // 控制界面渲染后端（仅 UI 使用，不参与雪花绘制）

#include "third_party/imgui/imgui.h"
#include "third_party/imgui/imgui_impl_win32.h"
#include "third_party/imgui/imgui_impl_dx11.h"

// imgui_impl_win32.h 把该声明刻意放在 #if 0 里（避免头文件反向依赖 <windows.h>），
// 官方要求调用方自行前置声明。我们本来就包含 <windows.h>，直接声明即可。
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg,
                                                             WPARAM wParam, LPARAM lParam);

#include <vector>       // 粒子容器
#include <chrono>       // 帧间隔 dt
#include <random>       // 粒子随机参数

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")   // 托盘
#pragma comment(lib, "d3d11.lib")     // UI 渲染
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "advapi32.lib")  // 注册表：开机自启 / 设置持久化
#pragma comment(lib, "winmm.lib")     // timeBeginPeriod（仅老系统兜底路径使用）

// -----------------------------------------------------------------------------
// DPI manifest 嵌入说明
// -----------------------------------------------------------------------------
// Per-Monitor V2 必须靠外部 manifest 资源生效。链接器选项 /MANIFESTINPUT 不能
// 通过 #pragma comment(linker,...) 传递（会报 LNK4229 无效指令），必须在链接
// 命令行显式给出，见 build.bat：
//
//     cl ... wt_snow.cpp /link /MANIFESTINPUT:wt_snow.manifest ...
//
// 若忘记加该选项，程序仍可运行：源码内 enable_per_monitor_dpi() 会调用
// SetProcessDpiAwarenessContext 做运行时兜底，但推荐用 manifest 作为第一优先。
// -----------------------------------------------------------------------------

// =============================================================================
// [1] 默认参数（首次运行 / 恢复默认时使用；运行时以 g_set 为准）
// =============================================================================
#define DEF_COUNT              170          // 每个 Overlay 的雪花粒子总数
#define DEF_FALL_MIN            18.0f       // 纵向下落速度下限 px/s
#define DEF_FALL_MAX            72.0f       // 纵向下落速度上限 px/s
#define DEF_SWAY_AMP_MIN         3.0f       // 横向摇摆幅度下限 px
#define DEF_SWAY_AMP_MAX        26.0f       // 横向摇摆幅度上限 px
#define DEF_SWAY_HZ_MIN          0.08f      // 横向摇摆频率下限 Hz
#define DEF_SWAY_HZ_MAX          0.50f      // 横向摇摆频率上限 Hz
#define DEF_RADIUS_MIN           1.1f       // 雪花半径下限 px
#define DEF_RADIUS_MAX           3.6f       // 雪花半径上限 px
#define DEF_OPACITY              0.94f      // 雪花整体不透明度 0~1
#define SNOW_COLOR              RGB(250, 253, 255)  // 雪花颜色（近白微冷调）

// --- 抗锯齿 / 柔和度参数（视觉常量，不开放给 UI） ---
#define SNOW_FEATHER_PX          1.0f       // 边缘羽化宽度 px；设 0 退化为硬边
#define SNOW_HALO_SCALE          2.05f      // 光晕外径 = 半径 × 该系数
#define SNOW_HALO_STRENGTH       0.26f      // 光晕峰值不透明度；设 0 关闭光晕
#define SNOW_DEPTH_TONE_MIN      0.55f      // 最远处（小雪花）的亮度系数
#define SNOW_DEPTH_TONE_MAX      1.00f      // 最近处（大雪花）的亮度系数

// --- 取值范围（UI 滑块边界，同时也是注册表读入的钳制范围） ---
#define LIM_COUNT_MIN           10
#define LIM_COUNT_MAX          800
#define LIM_RADIUS_MIN         0.6f
#define LIM_RADIUS_MAX        10.0f
#define LIM_FALL_MIN           2.0f
#define LIM_FALL_MAX         200.0f
#define LIM_OPACITY_MIN        0.10f
#define LIM_OPACITY_MAX        1.00f
#define LIM_FPS_MIN            30
#define LIM_FPS_MAX           240
#define DEF_FPS                60           // 默认帧率：60FPS 已足够顺滑

#define FRAME_INTERVAL_MS        33         // 旧版 SetTimer 周期（保留注释参考）
#define MAX_FRAME_DT             0.20f      // dt 夹紧，防止卡顿后粒子瞬移
#define UI_FRAME_INTERVAL_MS     16         // UI 刷新上限 ≈ 60FPS

// 目标进程映像名：Win11 应用包版 WT 的真实宿主是 WindowsTerminal.exe，
// wt.exe 只是应用执行别名。两者都匹配，保证 Win10/11 均可识别。
#define WT_EXE_NAME             L"wt.exe"
#define WT_EXE_NAME_ALT         L"WindowsTerminal.exe"
#define MATCH_WINDOWS_TERMINAL  1

#define ENABLE_TRAY             1           // 托盘图标 + 右键菜单
#define ENABLE_HOTKEY           1           // F12 全局启停
#define HOTKEY_VK               VK_F12

#define TIMER_FRAME_ID          1
#define TIMER_UI_ID             2
#define TIMER_TRAY_ID           3           // 托盘注册失败后的重试定时器
#define HOTKEY_ID               1           // F12：雪花总开关
#define HOTKEY_UI_ID            2           // 用户自定义：显示/隐藏控制面板
#define TRAY_ICON_ID            1
#define WM_TRAY_CALLBACK        (WM_APP + 1)
#define WM_APP_SHOW_UI          (WM_APP + 2)   // 二次启动时唤起主界面

// 图标资源 ID（见 app.rc）
#define IDI_APP                 101

// 默认面板热键：Ctrl + Alt + F12（与单独的 F12 雪花开关区分开）
#define DEF_HK_MOD              (MOD_CONTROL | MOD_ALT)
#define DEF_HK_VK               VK_F12

// 设置变更脏标记
#define DIRTY_COUNT             0x1
#define DIRTY_SIZE              0x2
#define DIRTY_SPEED             0x4
#define DIRTY_ALL               (DIRTY_COUNT | DIRTY_SIZE | DIRTY_SPEED)

// =============================================================================
// [2] 分层表面 RAII 封装：32bpp DIB + 内存 DC + 像素直写指针
//     析构自动释放 DC / 位图，杜绝 GDI 与内存泄漏
// =============================================================================
struct Surface {
    HDC     dc;       // 内存 DC
    HBITMAP bmp;      // 32bpp 顶层 DIB（自上而下）
    HGDIOBJ oldBmp;   // DC 默认位图句柄，释放时需恢复，绝不 DeleteObject
    void*   bits;     // DIB 像素首地址（BGRA 顺序，预乘 alpha）
    int     w, h;

    Surface() : dc(nullptr), bmp(nullptr), oldBmp(nullptr), bits(nullptr), w(0), h(0) {}
    ~Surface() { release(); }

    void release() {
        if (dc) {
            if (bmp) {
                SelectObject(dc, oldBmp);   // 先摘除再删除，避免"对象仍被选中"
                DeleteObject(bmp);
                bmp = nullptr;
            }
            DeleteDC(dc);
            dc = nullptr;
        }
        oldBmp = nullptr;
        bits = nullptr;
        w = h = 0;
    }

    // 用 CreateDIBSection 而非 CreateCompatibleBitmap：只有 DIB 才有可直接
    // 读写的像素内存，才能逐像素写入 alpha 做抗锯齿。
    bool ensure(int nw, int nh) {
        if (nw <= 0 || nh <= 0) return false;
        if (!dc) {
            dc = CreateCompatibleDC(nullptr);
            if (!dc) return false;
        }
        if (bmp && w == nw && h == nh) return true;

        if (bmp) {                          // 旧表面先摘除再销毁
            SelectObject(dc, oldBmp);
            DeleteObject(bmp);
            bmp = nullptr;
            bits = nullptr;
        }

        BITMAPINFO bi;
        ZeroMemory(&bi, sizeof(bi));
        bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth       = nw;
        bi.bmiHeader.biHeight      = -nh;   // 负高度 = 自上而下，行序与屏幕一致
        bi.bmiHeader.biPlanes      = 1;
        bi.bmiHeader.biBitCount    = 32;
        bi.bmiHeader.biCompression = BI_RGB;

        void*   pixels = nullptr;
        HBITMAP nb = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &pixels, nullptr, 0);
        if (!nb || !pixels) {
            if (nb) DeleteObject(nb);
            return false;
        }

        HGDIOBJ prev = SelectObject(dc, nb);
        if (!prev || prev == HGDI_ERROR) {
            DeleteObject(nb);
            return false;
        }
        if (!oldBmp) oldBmp = prev;         // 首次：记录 DC 默认位图

        bmp  = nb;
        bits = pixels;
        w    = nw;
        h    = nh;
        return true;
    }
};

// =============================================================================
// [3] 数据结构与全局状态
// =============================================================================
struct SnowSettings {
    int   count;        // 粒子数量
    float rMin;         // 半径下限 px
    float rMax;         // 半径上限 px
    float fallMin;      // 下落速度下限 px/s
    float fallMax;      // 下落速度上限 px/s
    float opacity;      // 不透明度 0~1
    int   fps;          // 动画帧率
    bool  enabled;      // 雪花总开关
    bool  autostart;    // 开机自启
    UINT  hkMod;        // 面板热键修饰键（MOD_*），0 表示未设置
    UINT  hkVk;         // 面板热键虚拟键码
};

// 单个雪花粒子
struct Snowflake {
    float x;        // 基准横坐标（不含摇摆偏移）
    float y;        // 纵坐标
    float vy;       // 纵向下落速度 px/s
    float swayAmp;  // 横向摇摆幅度 px
    float swayHz;   // 横向摇摆频率 Hz
    float phase;    // 摇摆相位 [0, 2π)
    float radius;   // 雪花半径 px
    float tone;     // 亮度系数（远小近大做景深，0~1）
};

// 一个 WT 窗口对应的叠加层
struct Overlay {
    HWND      hwnd;        // 叠加层窗口句柄
    HWND      target;      // 绑定的 WT 顶层窗口句柄
    Surface   surf;        // 32bpp 逐像素 alpha 表面
    std::vector<Snowflake> flakes;
    int  cx, cy;           // 上次同步的屏幕坐标
    int  cw, ch;           // 上次同步的客户区尺寸
    bool shown;            // 当前是否可见
    bool needScatter;      // 新建后需整屏重新播撒

    Overlay() : hwnd(nullptr), target(nullptr), cx(0), cy(0), cw(0), ch(0),
                shown(false), needScatter(true) {}
};

static HINSTANCE g_inst    = nullptr;
static HWND      g_host    = nullptr;   // 隐藏宿主窗口：定时器 / 热键 / 托盘消息
static HWND      g_uiWnd   = nullptr;   // 控制界面窗口
static HANDLE    g_mutex   = nullptr;   // 单实例互斥体
static HDC       g_screenDC = nullptr;  // 屏幕 DC，全程复用
static HANDLE    g_hTick    = nullptr;  // 帧节拍：高精度等待定时器
static UINT      g_taskbarCreatedMsg = 0;
static bool      g_trayAdded = false;   // 托盘图标是否已成功注册

static SnowSettings g_set;                     // 运行时设置
static int          g_dirty = 0;               // 待应用的设置变更
static bool         g_settingsDirty = false;   // 需要落盘

static std::vector<Overlay*> g_layers;  // 每个 WT 窗口一个元素

static const wchar_t* kOverlayClass = L"WtSnowOverlayWindow";
static const wchar_t* kHostClass    = L"WtSnowHostWindow";
static const wchar_t* kUiClass      = L"WtSnowUiWindow";

static std::mt19937 g_rng(
    (unsigned)std::chrono::high_resolution_clock::now().time_since_epoch().count());
static std::chrono::steady_clock::time_point g_lastTick;

// 雪花帧率实测（供 UI 显示，也方便验证定时器是否真的跑在目标帧率上）
static int    g_snowFrames  = 0;
static double g_snowSecsAcc = 0.0;
static float  g_snowFps     = 0.0f;

// 前置声明
static void tick_frame();
static void sync_overlay(Overlay* o);
static void hide_overlay(Overlay* o);
static void destroy_layer_at(size_t idx);
static void set_enabled(bool on);
static void settings_apply_dirty();
static void settings_save();
static bool autostart_query();
static bool autostart_apply(bool on);
static LRESULT CALLBACK host_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp);
static bool register_classes();
static void shutdown_all();
static void ui_show();
static void ui_hide();
static bool tray_add(HWND owner);
static LRESULT CALLBACK ui_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp);

// =============================================================================
// [4] 数学 / 随机辅助（不引入 <cmath>）
// =============================================================================
static float frand(float lo, float hi) {
    if (hi <= lo) return lo;
    std::uniform_real_distribution<float> d(lo, hi);
    return d(g_rng);
}

static float clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int clampi(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

// sin 多项式近似，[-π, π] 内误差 < 1e-4，足够驱动摇摆
static float fast_sin(float x) {
    const float PI     = 3.14159265f;
    const float TWO_PI = 6.28318531f;
    while (x >   PI) x -= TWO_PI;
    while (x <  -PI) x += TWO_PI;
    const float x2 = x * x;
    // x - x^3/3! + x^5/5! - x^7/7!
    return x * (1.0f - x2 / 6.0f + x2 * x2 / 120.0f - x2 * x2 * x2 / 5040.0f);
}

// sqrt 快速实现：位运算种子 + 两次 Newton 迭代，相对误差 ~1e-6
static float fast_sqrt(float v) {
    if (v <= 0.0f) return 0.0f;
    union { float f; unsigned u; } cvt;
    cvt.f = v;
    cvt.u = (cvt.u >> 1) + 0x1FC00000u;   // 近似 sqrt 的指数/尾数折半种子
    float x = cvt.f;
    x = 0.5f * (x + v / x);
    x = 0.5f * (x + v / x);
    return x;
}

// =============================================================================
// [5] 雪花粒子：播种 / 更新 / 抗锯齿渲染 / 提交分层表面
// =============================================================================
static float flake_depth(float r) {
    const float span = g_set.rMax - g_set.rMin;
    if (span < 0.0001f) return 1.0f;
    return clampf((r - g_set.rMin) / span, 0.0f, 1.0f);
}

// 按当前设置重掷单个粒子的全部随机属性
static void flake_reroll(Snowflake& f, bool positionToo, float wmax, float hmax) {
    f.radius  = frand(g_set.rMin, g_set.rMax);
    f.swayAmp = frand(DEF_SWAY_AMP_MIN, DEF_SWAY_AMP_MAX);
    f.swayHz  = frand(DEF_SWAY_HZ_MIN, DEF_SWAY_HZ_MAX);
    f.phase   = frand(0.0f, 6.28318531f);

    // 半径越大下落越快、越亮，形成近/远景深层次
    const float depth = flake_depth(f.radius);
    f.vy   = frand(g_set.fallMin, g_set.fallMax) * (0.70f + 0.55f * depth);
    f.tone = SNOW_DEPTH_TONE_MIN + (SNOW_DEPTH_TONE_MAX - SNOW_DEPTH_TONE_MIN) * depth;

    if (positionToo) {
        f.x = frand(0.0f, wmax > 1.0f ? wmax : 1.0f);
        f.y = frand(0.0f, hmax > 1.0f ? hmax : 1.0f);
    } else {
        if (f.x > wmax) f.x = frand(0.0f, wmax > 1.0f ? wmax : 1.0f);
        if (f.y > hmax) f.y = frand(0.0f, hmax > 1.0f ? hmax : 1.0f);
    }
}

static void scatter_flakes(Overlay* o, bool reset) {
    const int need = g_set.count;
    if ((int)o->flakes.size() != need) o->flakes.resize(need);

    const float wmax = (float)o->cw;
    const float hmax = (float)o->ch;

    for (int i = 0; i < need; ++i) {
        Snowflake& f = o->flakes[i];
        flake_reroll(f, reset, wmax, hmax);
        if (reset) {
            // 初始铺满全屏，避免"从零开始"的观感
            f.y = frand(-hmax * 0.20f, hmax);
        }
    }
}

// 设置变化后增量应用，避免整屏重播造成的闪烁
static void settings_apply_dirty() {
    if (!g_dirty) return;

    for (size_t li = 0; li < g_layers.size(); ++li) {
        Overlay* o = g_layers[li];
        const float wmax = (float)o->cw;
        const float hmax = (float)o->ch;

        if (g_dirty & DIRTY_COUNT) {
            const size_t want = (size_t)g_set.count;
            while (o->flakes.size() < want) {
                Snowflake f;
                ZeroMemory(&f, sizeof(f));
                flake_reroll(f, true, wmax, hmax);
                f.y = frand(-hmax * 0.2f, hmax * 0.5f);   // 新增的从上方进入
                o->flakes.push_back(f);
            }
            if (o->flakes.size() > want) o->flakes.resize(want);
        }

        if (g_dirty & (DIRTY_SIZE | DIRTY_SPEED)) {
            for (size_t i = 0; i < o->flakes.size(); ++i) {
                Snowflake& f = o->flakes[i];
                if (g_dirty & DIRTY_SIZE) {
                    if (f.radius < g_set.rMin || f.radius > g_set.rMax) {
                        f.radius = frand(g_set.rMin, g_set.rMax);
                    }
                    const float depth = flake_depth(f.radius);
                    f.tone = SNOW_DEPTH_TONE_MIN +
                             (SNOW_DEPTH_TONE_MAX - SNOW_DEPTH_TONE_MIN) * depth;
                }
                if (g_dirty & DIRTY_SPEED) {
                    const float depth = flake_depth(f.radius);
                    f.vy = frand(g_set.fallMin, g_set.fallMax) * (0.70f + 0.55f * depth);
                }
            }
        }
    }
    g_dirty = 0;
}

static void update_flakes(Overlay* o, float dt) {
    const float TWO_PI = 6.28318531f;
    const float wmax   = (float)o->cw;
    const float hmax   = (float)o->ch;

    for (size_t i = 0; i < o->flakes.size(); ++i) {
        Snowflake& f = o->flakes[i];

        f.y     += f.vy * dt;                       // 纵向下落
        f.phase += f.swayHz * TWO_PI * dt;          // 摇摆相位推进
        if (f.phase >= TWO_PI) f.phase -= TWO_PI;

        if (f.y - f.radius > hmax) {                // 超出下边界 → 重置到顶部
            f.y       = -f.radius - frand(0.0f, hmax * 0.30f);
            f.x       = frand(0.0f, wmax > 1.0f ? wmax : 1.0f);
            f.radius  = frand(g_set.rMin, g_set.rMax);
            f.vy      = frand(g_set.fallMin, g_set.fallMax);
            f.swayAmp = frand(DEF_SWAY_AMP_MIN, DEF_SWAY_AMP_MAX);
            f.swayHz  = frand(DEF_SWAY_HZ_MIN, DEF_SWAY_HZ_MAX);
            f.phase   = frand(0.0f, TWO_PI);
            const float depth = flake_depth(f.radius);
            f.tone = SNOW_DEPTH_TONE_MIN +
                     (SNOW_DEPTH_TONE_MAX - SNOW_DEPTH_TONE_MIN) * depth;
            continue;
        }
        // 横向越界环绕，保持屏内粒子密度均匀
        if (f.x < -8.0f)            f.x = wmax + 6.0f;
        else if (f.x > wmax + 8.0f) f.x = -6.0f;
    }
}

// -----------------------------------------------------------------------------
// 抗锯齿渲染：直接写 32bpp DIB 像素
// -----------------------------------------------------------------------------
// 覆盖率模型：以像素中心到圆心的距离 d 求解析覆盖率
//     core = clamp(r + feather/2 - d, 0, 1)
// 即边缘在 1px 带宽内线性过渡，等价于对圆做一阶盒式滤波，得到平滑软边；
// 再叠一层径向二次衰减光晕 halo = (1 - d/haloR)^2 * strength，
// 取 max(core, halo) 保证两段在交界处连续（否则会出现一圈亮度跳变的环）。
// 每个粒子只遍历自身包围盒（约 16×16 像素）。
static void render_flakes(Overlay* o) {
    if (!o->surf.bits || o->cw <= 0 || o->ch <= 0) return;

    BYTE* const base   = (BYTE*)o->surf.bits;
    const int   stride = o->cw * 4;

    ZeroMemory(base, (size_t)stride * (size_t)o->ch);   // 全透明清屏

    const int cr = (int)GetRValue(SNOW_COLOR);
    const int cg = (int)GetGValue(SNOW_COLOR);
    const int cb = (int)GetBValue(SNOW_COLOR);
    const float halfFeather = SNOW_FEATHER_PX * 0.5f;
    const float opacity = g_set.opacity;

    for (size_t i = 0; i < o->flakes.size(); ++i) {
        const Snowflake& f = o->flakes[i];

        const float fx = f.x + fast_sin(f.phase) * f.swayAmp;   // 含摇摆偏移
        const float fy = f.y;
        const float r  = f.radius;
        if (r <= 0.0f) continue;

        const float haloR = r * SNOW_HALO_SCALE + SNOW_FEATHER_PX;
        const float in2   = (r - halfFeather) * (r - halfFeather);  // 实心内核
        const float out2  = haloR * haloR;                          // 光晕外沿
        const float tone  = f.tone * opacity;

        int x0 = (int)fx - (int)haloR - 1; if (x0 < 0) x0 = 0;
        int x1 = (int)fx + (int)haloR + 1; if (x1 > o->cw - 1) x1 = o->cw - 1;
        int y0 = (int)fy - (int)haloR - 1; if (y0 < 0) y0 = 0;
        int y1 = (int)fy + (int)haloR + 1; if (y1 > o->ch - 1) y1 = o->ch - 1;
        if (x0 > x1 || y0 > y1) continue;

        for (int py = y0; py <= y1; ++py) {
            const float dy  = (float)py + 0.5f - fy;
            const float dy2 = dy * dy;
            BYTE* const row = base + (size_t)py * (size_t)stride;

            for (int px = x0; px <= x1; ++px) {
                const float dx = (float)px + 0.5f - fx;
                const float d2 = dx * dx + dy2;
                if (d2 > out2) continue;                    // 完全在包围盒外

                float cov;
                if (d2 <= in2) {
                    cov = 1.0f;                             // 实心内核，免开方
                } else {
                    const float d = fast_sqrt(d2);

                    float core = (r + halfFeather) - d;     // 边缘线性羽化
                    if (core < 0.0f) core = 0.0f;
                    else if (core > 1.0f) core = 1.0f;

                    const float t = d / haloR;
                    float halo = 0.0f;
                    if (t < 1.0f) {
                        const float h = 1.0f - t;
                        halo = h * h * SNOW_HALO_STRENGTH;
                    }
                    cov = (core > halo) ? core : halo;      // 两段连续拼接
                }
                if (cov <= 0.0f) continue;

                int a = (int)(cov * tone * 255.0f + 0.5f);
                if (a <= 0) continue;
                if (a > 255) a = 255;

                // 预乘 alpha 叠加：R/G/B 与 A 按同一比例增长，
                // 结果恒满足 color <= alpha，符合 ULW_ALPHA 的预乘要求。
                BYTE* const p = row + px * 4;
                int v;
                v = p[0] + ((a * cb) >> 8); p[0] = (BYTE)(v > 255 ? 255 : v);
                v = p[1] + ((a * cg) >> 8); p[1] = (BYTE)(v > 255 ? 255 : v);
                v = p[2] + ((a * cr) >> 8); p[2] = (BYTE)(v > 255 ? 255 : v);
                v = p[3] + a;               p[3] = (BYTE)(v > 255 ? 255 : v);
            }
        }
    }
}

// 提交到分层窗口。UpdateLayeredWindow 同时接管"内容 + 位置"，
// 因此几何同步不再依赖 SetWindowPos 的移动参数（Z 序仍由它负责）。
static void present_overlay(Overlay* o) {
    if (!o->hwnd || !o->surf.dc || !g_screenDC) return;

    BLENDFUNCTION bf;
    bf.BlendOp             = AC_SRC_OVER;
    bf.BlendFlags          = 0;
    bf.SourceConstantAlpha = 255;   // 逐像素 alpha，不用常量透明度
    bf.AlphaFormat         = AC_SRC_ALPHA;

    POINT dst;  dst.x = o->cx;   dst.y = o->cy;
    POINT src;  src.x = 0;       src.y = 0;
    SIZE  size; size.cx = o->cw; size.cy = o->ch;

    UpdateLayeredWindow(o->hwnd, g_screenDC, &dst, &size,
                        o->surf.dc, &src, 0, &bf, ULW_ALPHA);
}

// =============================================================================
// [6] WT 窗口发现：EnumWindows + GetWindowThreadProcessId + 映像名比对
// =============================================================================
static bool str_ieq(const wchar_t* a, const wchar_t* b) {
    while (*a && *b) {
        wchar_t ca = *a, cb = *b;
        if (ca >= L'A' && ca <= L'Z') ca = (wchar_t)(ca + 32);
        if (cb >= L'A' && cb <= L'Z') cb = (wchar_t)(cb + 32);
        if (ca != cb) return false;
        ++a; ++b;
    }
    return *a == 0 && *b == 0;
}

static bool is_wt_process(DWORD pid) {
    if (pid == 0) return false;

    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hp) return false;

    wchar_t path[1024];
    DWORD   len = (DWORD)(sizeof(path) / sizeof(path[0]));
    const BOOL ok = QueryFullProcessImageNameW(hp, 0, path, &len);
    CloseHandle(hp);
    if (!ok) return false;

    const wchar_t* base = path;                 // 取文件名部分
    for (const wchar_t* p = path; *p; ++p)
        if (*p == L'\\' || *p == L'/') base = p + 1;

    if (str_ieq(base, WT_EXE_NAME)) return true;
#if MATCH_WINDOWS_TERMINAL
    if (str_ieq(base, WT_EXE_NAME_ALT)) return true;
#endif
    return false;
}

// 该 HWND 是否已被我们接管（同时排除叠加层 / UI 自身的窗口）
static bool is_tracked(HWND h) {
    for (size_t i = 0; i < g_layers.size(); ++i)
        if (g_layers[i]->target == h || g_layers[i]->hwnd == h) return true;
    return h == g_uiWnd || h == g_host;
}

static Overlay* create_layer(HWND target);   // 前置声明

static BOOL CALLBACK enum_wt_proc(HWND h, LPARAM) {
    if (!IsWindowVisible(h))                    return TRUE;  // 不可见窗口跳过
    if (GetWindow(h, GW_OWNER) != nullptr)      return TRUE;  // 顶层窗口才处理
    if (is_tracked(h))                          return TRUE;  // 已接管 / 自身窗口

    // 过滤掉进程内的辅助弹窗（无标题栏且非可缩放窗口的，一律不算主窗口）
    const LONG style = GetWindowLongW(h, GWL_STYLE);
    if (!(style & (WS_CAPTION | WS_THICKFRAME))) return TRUE;

    RECT rc;
    if (!GetClientRect(h, &rc))                 return TRUE;
    if (rc.right < 80 || rc.bottom < 80)        return TRUE;

    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) return TRUE;
    if (!is_wt_process(pid))                      return TRUE;

    create_layer(h);   // 识别到新的 WT 主窗口 → 建立独立叠加层
    return TRUE;
}

// =============================================================================
// [7] Overlay 生命周期
// =============================================================================
static void hide_overlay(Overlay* o) {
    if (o->shown && o->hwnd) {
        ShowWindow(o->hwnd, SW_HIDE);   // SW_HIDE 不会改变前台窗口
        o->shown = false;
    }
}

// 叠加窗口消息处理：纯被动，不接收任何输入
static LRESULT CALLBACK overlay_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    Overlay* o = (Overlay*)GetWindowLongPtrW(h, GWLP_USERDATA);

    switch (msg) {
    case WM_NCHITTEST:
        return HTTRANSPARENT;           // 双保险：命中测试穿透

    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;           // 永不因点击而激活

    case WM_ERASEBKGND:
        return 1;                       // 自绘，禁止系统擦背景（防闪烁）

    case WM_PAINT: {
        // 分层窗口的内容完全由 UpdateLayeredWindow 提交，
        // 这里只需把无效区清掉，不做任何绘制（否则会覆盖已提交的 alpha 表面）
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        EndPaint(h, &ps);
        return 0;
    }

    case WM_NCPAINT:
        return 0;                       // 无边框，跳过非客户区绘制

    case WM_SETCURSOR:
        return TRUE;

    case WM_DISPLAYCHANGE:
        if (o) o->needScatter = true;
        return 0;

    default:
        break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static Overlay* create_layer(HWND target) {
    Overlay* o = new Overlay();
    o->target = target;

    o->hwnd = CreateWindowExW(
        WS_EX_LAYERED       // 分层透明
        | WS_EX_TRANSPARENT // 鼠标穿透
        | WS_EX_NOACTIVATE  // 永不抢焦点
        | WS_EX_TOOLWINDOW, // 不进任务栏 / Alt+Tab
        kOverlayClass, L"", WS_POPUP,
        0, 0, 0, 0, nullptr, nullptr, g_inst, nullptr);

    if (!o->hwnd) { delete o; return nullptr; }

    SetWindowLongPtrW(o->hwnd, GWLP_USERDATA, (LONG_PTR)o);

    // 注意：这里刻意不调用 SetLayeredWindowAttributes。
    // 一旦使用了 UpdateLayeredWindow（逐像素 alpha），就不能再混用色键/常量
    // alpha 属性，否则 Windows 会退回 LWA 路径并丢弃 per-pixel alpha。

    g_layers.push_back(o);
    return o;
}

static void destroy_layer(Overlay* o) {
    if (!o) return;
    if (o->hwnd) {
        SetWindowLongPtrW(o->hwnd, GWLP_USERDATA, 0);  // 断开回指，避免悬挂
        DestroyWindow(o->hwnd);
        o->hwnd = nullptr;
    }
    delete o;   // Surface 析构释放 DC/DIB，flakes 析构释放内存
}

static void destroy_layer_at(size_t idx) {
    if (idx >= g_layers.size()) return;
    Overlay* o = g_layers[idx];
    g_layers.erase(g_layers.begin() + (ptrdiff_t)idx);
    destroy_layer(o);
}

static void free_all_layers() {
    while (!g_layers.empty()) destroy_layer_at(g_layers.size() - 1);
}

// 同步：位置 / 尺寸 / Z 序（每帧调用，是"跟随拖动缩放"的唯一机制）
static void sync_overlay(Overlay* o) {
    if (!g_set.enabled) { hide_overlay(o); return; }

    HWND t = o->target;
    if (!t || IsIconic(t) || !IsWindowVisible(t)) {   // 最小化 / 不可见 → 隐藏
        hide_overlay(o);
        return;
    }

    RECT cr;
    if (!GetClientRect(t, &cr) || cr.right <= 0 || cr.bottom <= 0) {
        hide_overlay(o);
        return;
    }

    POINT tl; tl.x = 0; tl.y = 0;
    if (!ClientToScreen(t, &tl)) { hide_overlay(o); return; }

    RECT scr;
    scr.left   = tl.x;
    scr.top    = tl.y;
    scr.right  = tl.x + cr.right;
    scr.bottom = tl.y + cr.bottom;

    // 最大化时客户区会越过屏幕边缘若干像素，与所属显示器求交，避免雪花落在屏外
    HMONITOR mon = MonitorFromWindow(t, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi; mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) {
        RECT tmp;
        if (IntersectRect(&tmp, &scr, &mi.rcMonitor)) scr = tmp;
    }

    const int w = scr.right - scr.left;
    const int h = scr.bottom - scr.top;
    if (w <= 0 || h <= 0) { hide_overlay(o); return; }

    // ---- 尺寸变化：重建 32bpp 表面并按需重新播撒粒子 ----
    const bool sizeChanged = (w != o->cw || h != o->ch);
    if (sizeChanged || !o->surf.bmp) {
        if (!o->surf.ensure(w, h)) { hide_overlay(o); return; }

        const bool first = (o->cw <= 0 || o->ch <= 0);
        o->cw = w;
        o->ch = h;
        scatter_flakes(o, first || o->needScatter);
        o->needScatter = false;
    }
    o->cx = scr.left;
    o->cy = scr.top;

    // ---- Z 序：插到 WT 窗口紧邻上层 ----
    // GetWindow(GW_HWNDPREV) = 当前正好压在 WT 上面的那个窗口。
    // 把叠加层插到它后面（SetWindowPos 语义是"排在 hWndInsertAfter 之后"），
    // 叠加层即紧贴 WT 上层；若已有其它窗口顶到 WT 之上，则叠加层随之被盖住。
    // 位置与尺寸改由 UpdateLayeredWindow 提交，这里只做 Z 序与显示，
    // 因此统一带 SWP_NOMOVE | SWP_NOSIZE。
    HWND prev = GetWindow(t, GW_HWNDPREV);
    const bool zChanged = (prev != o->hwnd);

    if (zChanged || !o->shown) {
        UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER;
        HWND after = nullptr;
        if (zChanged) {
            // prev == NULL 表示 WT 已处于非置顶 Z 序最高位，
            // 此时 HWND_TOP 恰好等价于"紧邻 WT 上层"，且不带 WS_EX_TOPMOST，
            // 真正的置顶窗口（任务栏、其它 topmost 窗口）依旧会遮住雪花。
            after = prev ? prev : HWND_TOP;
        } else {
            flags |= SWP_NOZORDER;   // 已经紧邻 WT 上层，不必动 Z 序
        }
        if (!o->shown) flags |= SWP_SHOWWINDOW;   // 显示但不激活

        SetWindowPos(o->hwnd, after, 0, 0, 0, 0, flags);
        o->shown = true;
    }
}

// =============================================================================
// [8] 设置持久化（HKCU\Software\WtSnowOverlay）+ 开机自启（Run 键）
//    用注册表而非 ini 文件：不在任意目录留文件，且随程序迁移即可生效。
// =============================================================================
#define REG_APP_KEY   L"Software\\WtSnowOverlay"
#define REG_RUN_KEY   L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define REG_RUN_VALUE L"WtSnowOverlay"
// 任务管理器"启动"选项卡的启用/禁用状态存放处
#define REG_APPROVED_KEY L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run"

static bool reg_read_dword(const wchar_t* name, DWORD* out) {
    DWORD type = 0, size = sizeof(DWORD), value = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, REG_APP_KEY, name,
                     RRF_RT_REG_DWORD, &type, &value, &size) != ERROR_SUCCESS)
        return false;
    *out = value;
    return true;
}

static void reg_write_dword(const wchar_t* name, DWORD v) {
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, REG_APP_KEY, 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS)
        return;
    RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE*)&v, sizeof(v));
    RegCloseKey(k);
}

static void settings_defaults() {
    g_set.count     = DEF_COUNT;
    g_set.rMin      = DEF_RADIUS_MIN;
    g_set.rMax      = DEF_RADIUS_MAX;
    g_set.fallMin   = DEF_FALL_MIN;
    g_set.fallMax   = DEF_FALL_MAX;
    g_set.opacity   = DEF_OPACITY;
    g_set.fps       = DEF_FPS;
    g_set.enabled   = true;
    g_set.autostart = autostart_query();
    g_set.hkMod     = DEF_HK_MOD;
    g_set.hkVk      = DEF_HK_VK;
}

static void settings_load() {
    settings_defaults();        // 先落一份默认值，注册表项缺失时即用默认

    DWORD v = 0;
    if (reg_read_dword(L"Count", &v))
        g_set.count = clampi((int)v, LIM_COUNT_MIN, LIM_COUNT_MAX);
    if (reg_read_dword(L"RadiusMin", &v))
        g_set.rMin = clampf((float)v / 100.0f, LIM_RADIUS_MIN, LIM_RADIUS_MAX);
    if (reg_read_dword(L"RadiusMax", &v))
        g_set.rMax = clampf((float)v / 100.0f, LIM_RADIUS_MIN, LIM_RADIUS_MAX);
    if (reg_read_dword(L"FallMin", &v))
        g_set.fallMin = clampf((float)v / 10.0f, LIM_FALL_MIN, LIM_FALL_MAX);
    if (reg_read_dword(L"FallMax", &v))
        g_set.fallMax = clampf((float)v / 10.0f, LIM_FALL_MIN, LIM_FALL_MAX);
    if (reg_read_dword(L"Opacity", &v))
        g_set.opacity = clampf((float)v / 100.0f, LIM_OPACITY_MIN, LIM_OPACITY_MAX);
    if (reg_read_dword(L"Fps", &v))
        g_set.fps = clampi((int)v, LIM_FPS_MIN, LIM_FPS_MAX);
    if (reg_read_dword(L"Enabled", &v))
        g_set.enabled = (v != 0);

    // 热键：两个 DWORD 一起判断，避免只读到一半造成"有修饰键无主键"
    DWORD hkMod = 0, hkVk = 0;
    if (reg_read_dword(L"HotkeyMod", &hkMod) && reg_read_dword(L"HotkeyVk", &hkVk)) {
        g_set.hkMod = hkMod;
        g_set.hkVk  = hkVk;
    }

    // 交叉约束兜底：防止手工改注册表或旧数据造成反向区间
    if (g_set.rMax < g_set.rMin + 0.2f)       g_set.rMax = g_set.rMin + 0.2f;
    if (g_set.fallMax < g_set.fallMin + 5.0f) g_set.fallMax = g_set.fallMin + 5.0f;
}

static void settings_save() {
    if (!g_settingsDirty) return;

    // 只在开始时开一次键，10 个值共用同一个句柄（原来每个值各开关一次）。
    // 打开失败就保留脏标记，下次调用再重试，不会静默丢配置。
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, REG_APP_KEY, 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) {
        return;
    }

    struct Entry { const wchar_t* name; DWORD value; };
    const Entry entries[] = {
        { L"Count",     (DWORD)g_set.count },
        { L"RadiusMin", (DWORD)(g_set.rMin * 100.0f + 0.5f) },
        { L"RadiusMax", (DWORD)(g_set.rMax * 100.0f + 0.5f) },
        { L"FallMin",   (DWORD)(g_set.fallMin * 10.0f + 0.5f) },
        { L"FallMax",   (DWORD)(g_set.fallMax * 10.0f + 0.5f) },
        { L"Opacity",   (DWORD)(g_set.opacity * 100.0f + 0.5f) },
        { L"Fps",       (DWORD)g_set.fps },
        { L"HotkeyMod", (DWORD)g_set.hkMod },
        { L"HotkeyVk",  (DWORD)g_set.hkVk },
        { L"Enabled",   g_set.enabled ? 1u : 0u },
    };
    for (int i = 0; i < (int)(sizeof(entries) / sizeof(entries[0])); ++i) {
        RegSetValueExW(k, entries[i].name, 0, REG_DWORD,
                       (const BYTE*)&entries[i].value, sizeof(DWORD));
    }
    RegCloseKey(k);

    g_settingsDirty = false;
}

static bool autostart_query() {
    // 这里只判断"值是否存在"，不关心内容，但缓冲区必须给足：
    // 若缓冲区小于实际数据，RegGetValue 返回 ERROR_MORE_DATA 而不是 ERROR_SUCCESS，
    // 用 8 字符小缓冲会把"已启用自启动"误判成未启用（注册表里存的是完整 exe 路径）。
    wchar_t buf[1024];
    DWORD   size = sizeof(buf);
    const LONG rc = RegGetValueW(HKEY_CURRENT_USER, REG_RUN_KEY, REG_RUN_VALUE,
                                 RRF_RT_REG_SZ, nullptr, buf, &size);
    return (rc == ERROR_SUCCESS) || (rc == ERROR_MORE_DATA);
}

// 写入形如 "C:\path\wt_snow.exe" 的带引号路径，避免安装路径含空格时启动失败
// -----------------------------------------------------------------------------
// 开机自启
//   只写 HKCU\...\Run 是不够的：任务管理器「启动」选项卡里被关过的条目，系统会在
//   Explorer\StartupApproved\Run 下留一个 12 字节状态值（首字节 0x02 启用 / 0x03 禁用）。
//   只要那里是"禁用"，Run 键写得再对，开机也不会拉起程序——这正是"勾了却没自启动"
//   最常见的成因。因此写入 Run 值的同时必须把该状态显式改写为"启用"。
// -----------------------------------------------------------------------------
static ULONGLONG g_autostartErrorAt = 0;   // 最近一次写失败的时刻，供 UI 提示

static void autostart_set_approved(bool enabled) {
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, REG_APPROVED_KEY, 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS)
        return;

    if (enabled) {
        BYTE data[12] = { 0x02 };          // 0x02 = 启用（其余字节为时间戳，置 0 即可）
        RegSetValueExW(k, REG_RUN_VALUE, 0, REG_BINARY, data, sizeof(data));
    } else {
        RegDeleteValueW(k, REG_RUN_VALUE);  // 关掉时连状态一起清，避免残留"禁用"记录
    }
    RegCloseKey(k);
}

static bool autostart_apply(bool on) {
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, REG_RUN_KEY, 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) {
        g_autostartErrorAt = GetTickCount64();
        return false;
    }

    bool ok = true;

    if (on) {
        wchar_t exe[MAX_PATH];
        const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) { RegCloseKey(k); g_autostartErrorAt = GetTickCount64(); return false; }

        wchar_t quoted[MAX_PATH + 4];
        size_t  j = 0;
        quoted[j++] = L'"';
        for (DWORD i = 0; i < n && j < (size_t)(MAX_PATH + 2); ++i) quoted[j++] = exe[i];
        quoted[j++] = L'"';
        quoted[j]   = 0;

        ok = RegSetValueExW(k, REG_RUN_VALUE, 0, REG_SZ,
                            (const BYTE*)quoted, (DWORD)((j + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;

        if (ok) {
            // 立刻回读校验：写失败时不再"静默成功"，UI 会亮红字
            wchar_t back[MAX_PATH + 4];
            DWORD   cb = sizeof(back);
            ok = RegGetValueW(HKEY_CURRENT_USER, REG_RUN_KEY, REG_RUN_VALUE,
                              RRF_RT_REG_SZ, nullptr, back, &cb) == ERROR_SUCCESS;
        }
        if (ok) autostart_set_approved(true);
    } else {
        RegDeleteValueW(k, REG_RUN_VALUE);
        autostart_set_approved(false);
    }
    RegCloseKey(k);

    if (!ok) g_autostartErrorAt = GetTickCount64();
    return ok;
}

// =============================================================================
// [9] 控制界面：Dear ImGui + Direct3D 11（原生 ImGui 主题）
//     UI 使用独立的 D3D11 设备与交换链，与覆盖层的 GDI 路径完全隔离：
//     即使 D3D 初始化失败（远程桌面 / 无可用适配器），雪花仍照常工作。
// =============================================================================
static ID3D11Device*           g_d3dDevice = nullptr;
static ID3D11DeviceContext*    g_d3dCtx    = nullptr;
static IDXGISwapChain*         g_swapChain = nullptr;
static ID3D11RenderTargetView* g_rtv       = nullptr;
static bool  g_imguiReady = false;
static bool  g_uiVisible  = false;
static bool  g_cjkFont    = false;
static float g_uiScale    = 1.0f;

static bool   g_uiOpen        = true;    // 绑定 ImGui 标题栏的关闭按钮
static bool   g_captureHotkey = false;   // 正在捕获新的面板热键
static bool   g_dragUi        = false;   // 正在用 ImGui 标题栏拖动 OS 窗口
static POINT  g_dragOfs       = { 0, 0 };
static bool   g_uiTrayWarn    = false;   // 托盘不可用导致无法隐藏
// UI 帧节流必须用高精度时钟：GetTickCount64 只有 ~15.6ms 精度，
// 用它做 16ms 节流会把 UI 卡到 30~40FPS。
static std::chrono::steady_clock::time_point g_lastUiRender;

static const float kUiBaseW = 470.0f;
static const float kUiBaseH = 540.0f;

// 中文字体缺失时自动回退英文标签，避免出现一片问号
static const char* T(const char* cn, const char* en) { return g_cjkFont ? cn : en; }

static bool ui_create_rtv() {
    ID3D11Texture2D* back = nullptr;
    if (FAILED(g_swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back)) || !back)
        return false;
    const HRESULT hr = g_d3dDevice->CreateRenderTargetView(back, nullptr, &g_rtv);
    back->Release();
    return SUCCEEDED(hr);
}

static void ui_destroy_rtv() {
    if (g_rtv) { g_rtv->Release(); g_rtv = nullptr; }
}

static bool ui_create_device(HWND hwnd) {
    DXGI_SWAP_CHAIN_DESC sd;
    ZeroMemory(&sd, sizeof(sd));
    sd.BufferCount                        = 2;
    sd.BufferDesc.Width                   = 0;
    sd.BufferDesc.Height                  = 0;
    sd.BufferDesc.Format                  = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator   = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags                              = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage                        = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow                       = hwnd;
    sd.SampleDesc.Count                   = 1;
    sd.SampleDesc.Quality                 = 0;
    sd.Windowed                           = TRUE;
    sd.SwapEffect                         = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    const D3D_FEATURE_LEVEL levels[2] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };

    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2,
        D3D11_SDK_VERSION, &sd, &g_swapChain, &g_d3dDevice, &level, &g_d3dCtx);

    if (hr == DXGI_ERROR_UNSUPPORTED) {   // 无独显 / 远程桌面等场景退回软件光栅
        hr = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2,
            D3D11_SDK_VERSION, &sd, &g_swapChain, &g_d3dDevice, &level, &g_d3dCtx);
    }
    if (FAILED(hr)) return false;

    return ui_create_rtv();
}

static void ui_release_device() {
    ui_destroy_rtv();
    if (g_swapChain) { g_swapChain->Release(); g_swapChain = nullptr; }
    if (g_d3dCtx)    { g_d3dCtx->Release();    g_d3dCtx    = nullptr; }
    if (g_d3dDevice) { g_d3dDevice->Release(); g_d3dDevice = nullptr; }
}

// 直接采用 Dear ImGui 原生主题（StyleColorsDark 默认配色 + 默认圆角/边框），
// 不覆盖任何颜色，只按 DPI 缩放尺寸，保证观感与 ImGui demo 一致。
static void ui_apply_style() {
    ImGui::StyleColorsDark();
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowBorderSize = 1.0f;
    s.WindowPadding    = ImVec2(10, 10);
    if (g_uiScale != 1.0f) s.ScaleAllSizes(g_uiScale);
}

// 字体：优先中文字体，缺失则退回内置字体 + 英文标签
// 字符集 = ImGui 的 2500 常用字 + 界面实际用到的字。
// 注意：Common 集合并不覆盖全部界面用字（"帧""渲"等就缺失），
// 缺字会画成方块，所以这里用 builder 把界面文字补进图集。
static ImVector<ImWchar> g_glyphRanges;     // 必须活到字体图集构建完成

static void ui_load_fonts() {
    ImGuiIO& io = ImGui::GetIO();
    const float px = 17.0f * g_uiScale;

    const char* candidates[] = {
        "C:/Windows/Fonts/msyh.ttc",     // 微软雅黑
        "C:/Windows/Fonts/msyhl.ttc",
        "C:/Windows/Fonts/simhei.ttf",   // 黑体
        "C:/Windows/Fonts/simsun.ttc",   // 宋体
        "C:/Windows/Fonts/consola.ttf",  // 等宽拉丁（仅兜底）
    };
    const int candidateCount = (int)(sizeof(candidates) / sizeof(candidates[0]));

    ImFontGlyphRangesBuilder builder;
    builder.AddRanges(io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
    builder.AddText(u8"帧渲染刷新实测数量最小大速度浓度动画热键显示隐藏本窗口请按下组合键取消"
                    u8"设置清除该已被其它程序占用系统启用开机自启动恢复默认托盘挂载终端个粒就绪");
    builder.BuildRanges(&g_glyphRanges);

    for (int i = 0; i < candidateCount; ++i) {
        if (GetFileAttributesA(candidates[i]) == INVALID_FILE_ATTRIBUTES) continue;

        ImFontConfig cfg;
        cfg.OversampleH = 1;
        cfg.OversampleV = 1;
        cfg.PixelSnapH  = true;
        cfg.FontNo      = 0;                     // .ttc 字体集合取第 0 号

        ImFont* f = io.Fonts->AddFontFromFileTTF(candidates[i], px, &cfg,
                                                 g_glyphRanges.Data);
        if (f) {
            g_cjkFont = (i < 4);                 // consola 不覆盖 CJK，需回退英文标签
            return;
        }
    }
    io.Fonts->AddFontDefault();
    g_cjkFont = false;
}

// 分区标题：直接用 ImGui 1.89.7+ 的原生 SeparatorText
static void ui_section(const char* title) {
    ImGui::Spacing();
    ImGui::SeparatorText(title);
}

// -----------------------------------------------------------------------------
// 热键：文本格式化 + 注册
// -----------------------------------------------------------------------------
static void hk_append(char* out, int cap, const char* add) {
    int n = 0;
    while (out[n]) ++n;
    for (int i = 0; add[i] && n + 1 < cap; ++i) out[n++] = add[i];
    out[n] = 0;
}

// 把 (修饰键, 虚拟键) 渲染成 "Ctrl + Alt + F12" 形式
static void hotkey_to_text(UINT mods, UINT vk, char* out, int cap) {
    if (!out || cap < 2) return;
    out[0] = 0;
    if (vk == 0) { hk_append(out, cap, "-"); return; }

    if (mods & MOD_CONTROL) hk_append(out, cap, "Ctrl + ");
    if (mods & MOD_ALT)     hk_append(out, cap, "Alt + ");
    if (mods & MOD_SHIFT)   hk_append(out, cap, "Shift + ");
    if (mods & MOD_WIN)     hk_append(out, cap, "Win + ");

    // 键盘按键名交给系统本地化（GetKeyNameText 需要扫描码，高位为扩展键标志）
    wchar_t name[64];
    name[0] = 0;
    const UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    if (sc != 0 && GetKeyNameTextW((LONG)(sc << 16), name, 64) > 0) {
        char utf8[96];
        const int n = WideCharToMultiByte(CP_UTF8, 0, name, -1, utf8, 96, nullptr, nullptr);
        if (n > 0) { hk_append(out, cap, utf8); return; }
    }

    const char* hex = "0123456789ABCDEF";     // 兜底：VK_XX
    char buf[8];
    buf[0] = 'V'; buf[1] = 'K'; buf[2] = '_';
    buf[3] = hex[(vk >> 4) & 0xF];
    buf[4] = hex[vk & 0xF];
    buf[5] = 0;
    hk_append(out, cap, buf);
}

static ULONGLONG g_hotkeyErrorAt = 0;   // 最近一次设置失败的时刻（GetTickCount64）

// 注册面板热键。返回是否成功；失败时恢复旧热键，避免一次误设就再也唤不出面板。
static bool hotkey_apply(UINT mods, UINT vk) {
    const UINT oldMod = g_set.hkMod;
    const UINT oldVk  = g_set.hkVk;

    UnregisterHotKey(g_host, HOTKEY_UI_ID);

    bool ok = false;
    if (vk != 0)
        ok = RegisterHotKey(g_host, HOTKEY_UI_ID, mods | MOD_NOREPEAT, vk) != FALSE;

    if (ok) {
        g_set.hkMod = mods;
        g_set.hkVk  = vk;
        if (mods != oldMod || vk != oldVk) g_settingsDirty = true;
    } else {
        if (oldVk)
            RegisterHotKey(g_host, HOTKEY_UI_ID, oldMod | MOD_NOREPEAT, oldVk);
        if (vk != 0) g_hotkeyErrorAt = GetTickCount64();
    }
    return ok;
}

static void ui_draw_panel() {
    ImGuiIO& io = ImGui::GetIO();

    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::Begin("WT Snowfall", &g_uiOpen,
                 ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                 ImGuiWindowFlags_NoBringToFrontOnFocus);

    // ---- 拖动：ImGui 标题栏 → 移动整个 OS 窗口（面板无系统边框）----
    {
        const ImVec2 wp = ImGui::GetWindowPos();
        const float  titleH = ImGui::GetFontSize() + ImGui::GetStyle().FramePadding.y * 2.0f;
        if (!g_dragUi && ImGui::IsWindowHovered() &&
            ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
            io.MousePos.y <= wp.y + titleH) {
            POINT p; GetCursorPos(&p);
            RECT  r; GetWindowRect(g_uiWnd, &r);
            g_dragOfs.x = p.x - r.left;
            g_dragOfs.y = p.y - r.top;
            g_dragUi = true;
        }
        if (g_dragUi) {
            if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                POINT p; GetCursorPos(&p);
                SetWindowPos(g_uiWnd, nullptr, p.x - g_dragOfs.x, p.y - g_dragOfs.y,
                             0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            } else {
                g_dragUi = false;
            }
        }
    }

    // 记录本帧初值，末尾对比得出脏标记
    const int   c0 = g_set.count;
    const float r0 = g_set.rMin, r1 = g_set.rMax;
    const float f0 = g_set.fallMin, f1 = g_set.fallMax;
    const float o0 = g_set.opacity;
    const bool  e0 = g_set.enabled;
    const bool  a0 = g_set.autostart;

    ImGui::PushItemWidth(250.0f * g_uiScale);

    ui_section(T("雪花", "SNOW"));
    ImGui::SliderInt(T("数量", "Count"), &g_set.count, LIM_COUNT_MIN, LIM_COUNT_MAX);
    ImGui::SliderFloat(T("最小尺寸", "Size min"), &g_set.rMin, LIM_RADIUS_MIN, 6.0f, "%.2f px");
    ImGui::SliderFloat(T("最大尺寸", "Size max"), &g_set.rMax, LIM_RADIUS_MIN, LIM_RADIUS_MAX, "%.2f px");
    ImGui::SliderFloat(T("最低速度", "Fall min"), &g_set.fallMin, LIM_FALL_MIN, 90.0f, "%.0f px/s");
    ImGui::SliderFloat(T("最高速度", "Fall max"), &g_set.fallMax, LIM_FALL_MIN, LIM_FALL_MAX, "%.0f px/s");
    ImGui::SliderFloat(T("浓度", "Opacity"), &g_set.opacity, LIM_OPACITY_MIN, LIM_OPACITY_MAX, "%.2f");

    // 交叉约束：上限不得低于下限，避免零跨度导致所有粒子同尺寸/同速度
    if (g_set.rMax < g_set.rMin + 0.2f)       g_set.rMax = g_set.rMin + 0.2f;
    if (g_set.fallMax < g_set.fallMin + 5.0f) g_set.fallMax = g_set.fallMin + 5.0f;

    ui_section(T("动画", "ANIMATION"));
    ImGui::SliderInt(T("帧率", "Frame rate"), &g_set.fps, LIM_FPS_MIN, LIM_FPS_MAX, "%d FPS");
    ImGui::TextDisabled(T("实测 %.0f FPS", "measured %.0f FPS"), g_snowFps);

    ui_section(T("热键", "HOTKEY"));
    {
        char hk[96];
        hotkey_to_text(g_set.hkMod, g_set.hkVk, hk, (int)sizeof(hk));

        ImGui::TextUnformatted(T("显示/隐藏本窗口", "Show/hide this panel"));
        ImGui::SameLine();
        if (g_captureHotkey) {
            ImGui::TextColored(ImVec4(1.00f, 0.75f, 0.25f, 1.00f), "%s",
                               T("请按下组合键…（Esc 取消）", "press keys... (Esc to cancel)"));
        } else {
            ImGui::TextUnformatted(hk);
        }

        if (g_captureHotkey) {
            if (ImGui::Button(T("取消", "Cancel"))) g_captureHotkey = false;
        } else {
            if (ImGui::Button(T("设置热键", "Set"))) g_captureHotkey = true;
            ImGui::SameLine();
            if (ImGui::Button(T("清除", "Clear"))) hotkey_apply(0, 0);
        }

        if (g_hotkeyErrorAt && GetTickCount64() - g_hotkeyErrorAt < 3000) {
            ImGui::TextColored(ImVec4(1.00f, 0.40f, 0.40f, 1.00f), "%s",
                               T("该组合键已被其它程序占用", "that combination is already taken"));
        }
    }

    ui_section(T("系统", "SYSTEM"));
    if (ImGui::Checkbox(T("启用雪花（F12）", "Enable snow (F12)"), &g_set.enabled)) {
        set_enabled(g_set.enabled);
    }
    if (ImGui::Checkbox(T("开机自启动", "Run at startup"), &g_set.autostart)) {
        autostart_apply(g_set.autostart);
    }
    if (g_autostartErrorAt && GetTickCount64() - g_autostartErrorAt < 4000) {
        ImGui::TextColored(ImVec4(1.00f, 0.40f, 0.40f, 1.00f), "%s",
                           T("写入自启动失败（权限或组策略限制）",
                             "failed to write the startup entry"));
    }

    ImGui::PopItemWidth();

    ImGui::Spacing();
    const float btnW = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
    if (ImGui::Button(T("恢复默认", "Defaults"), ImVec2(btnW, 0))) {
        const bool keepAuto = g_set.autostart;
        const UINT keepMod  = g_set.hkMod;
        const UINT keepVk   = g_set.hkVk;
        settings_defaults();
        g_set.autostart = keepAuto;      // 自启与热键属于用户环境配置，不随"恢复默认"重置
        g_set.hkMod     = keepMod;
        g_set.hkVk      = keepVk;
        g_dirty |= DIRTY_ALL;
        g_settingsDirty = true;
        set_enabled(g_set.enabled);
    }
    ImGui::SameLine();
    if (ImGui::Button(T("隐藏到托盘", "Hide to tray"), ImVec2(btnW, 0))) {
        // 不能在正在绘制的帧里隐藏窗口，Post 出去由消息循环处理
        PostMessageW(g_uiWnd, WM_CLOSE, 0, 0);
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::TextDisabled(T("已挂载 %d 个终端窗口，共 %d 个粒子",
                          "%d terminal window(s), %d flakes"),
                        (int)g_layers.size(), (int)g_layers.size() * g_set.count);

#if ENABLE_TRAY
    if (g_uiTrayWarn) {
        ImGui::TextColored(ImVec4(1.00f, 0.45f, 0.45f, 1.00f), "%s",
                           T("托盘图标不可用且未设置热键，面板将保持显示",
                             "tray unavailable and no hotkey: panel stays open"));
        if (ImGui::Button(T("重试注册托盘图标", "Retry tray icon"))) {
            if (tray_add(g_host)) g_uiTrayWarn = false;
        }
    }
#endif

    ImGui::End();

    // 标题栏的 × 被点击（p_open 变成 false）→ 收进托盘
    if (!g_uiOpen) {
        g_uiOpen = true;                 // 复位，下次显示时窗口仍是"打开"状态
        PostMessageW(g_uiWnd, WM_CLOSE, 0, 0);
    }

    // ---- 脏标记汇总 ----
    if (g_set.count != c0)                          g_dirty |= DIRTY_COUNT;
    if (g_set.rMin != r0 || g_set.rMax != r1)       g_dirty |= DIRTY_SIZE;
    if (g_set.fallMin != f0 || g_set.fallMax != f1) g_dirty |= DIRTY_SPEED;
    if (g_set.opacity != o0)                        g_settingsDirty = true;
    if (g_set.enabled != e0)                        g_settingsDirty = true;
    if (g_set.autostart != a0)                      g_settingsDirty = true;
    if (g_dirty)                                    g_settingsDirty = true;

    // 编辑一提交就立刻落盘（滑块松开、复选框点击的那一刻）。
    // 只在"没有控件处于激活态"时保存：拖动过程中每帧都写盘既浪费也没必要，
    // 而松手即存可以保证进程随后被任务管理器结束、崩溃、断电都不会丢配置。
    if (g_settingsDirty && !ImGui::IsAnyItemActive()) {
        settings_save();
    }
}

static void ui_render() {
    if (!g_imguiReady || !g_rtv || !g_swapChain) return;

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    ui_draw_panel();

    ImGui::Render();

    const float clear[4] = { 0.10f, 0.10f, 0.10f, 1.0f };   // 与 ImGui 原生窗口底色接近
    g_d3dCtx->OMSetRenderTargets(1, &g_rtv, nullptr);
    g_d3dCtx->ClearRenderTargetView(g_rtv, clear);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

    // 不用 vsync：雪花定时器与 UI 共用同一消息循环，Present(1,0) 会阻塞
    // 最多一个刷新周期，拖慢 33ms 的雪花帧。UI 是小窗口，撕裂不可见。
    g_swapChain->Present(0, 0);
}

static void ui_show() {
    if (!g_uiWnd) return;

    // 先把面板提到"非置顶 Z 序最高位"，再显示。
    // 原因：窗口隐藏后其 Z 序槽位仍被保留，重新 SW_SHOW 时会回到旧槽位；
    // 若该槽位此时位于雪花覆盖层之下，就会出现"雪花盖住设置面板"。
    // 提到最高位后，每帧的覆盖层重排又会把它插回 WT 紧邻上层，二者不会打架。
    SetWindowPos(g_uiWnd, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);

    // Windows 前台锁定：从热键 / 托盘 / 二次启动唤起时，SetForegroundWindow
    // 常被静默拒绝（窗口虽显示却压在下层）。用"瞬时置顶"绕过该规则，
    // 立刻取消 TOPMOST，不改变窗口的持久置顶状态。
    if (!SetForegroundWindow(g_uiWnd)) {
        SetWindowPos(g_uiWnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        SetWindowPos(g_uiWnd, HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE);
        SetForegroundWindow(g_uiWnd);
    }
    SetFocus(g_uiWnd);

    g_uiVisible = true;
    // 让主循环立刻渲染一帧，避免出现空白窗口
    g_lastUiRender = std::chrono::steady_clock::now() - std::chrono::seconds(1);
}

static void ui_hide() {
    if (g_uiWnd && g_uiVisible) {
        // 兜底：既没有托盘图标、又没设热键时拒绝隐藏。
        // 否则用户一关面板就再也找不回程序（这正是之前"关掉就以为退出了"的成因之一）。
        if (!g_trayAdded && g_set.hkVk == 0) {
            g_uiTrayWarn = true;
            return;
        }
        ShowWindow(g_uiWnd, SW_HIDE);
        g_uiVisible = false;
        g_uiTrayWarn = false;
    }
    g_captureHotkey = false;     // 收起时取消未完成的热键捕获
    settings_save();             // 收进托盘即落盘，避免异常退出丢设置
}

static LRESULT CALLBACK ui_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    // 热键捕获优先于 ImGui：此时要把按键当"数据"，不能让它被控件消费
    if (g_captureHotkey) {
        if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) {
            const UINT vk = (UINT)wp;
            if (vk == VK_ESCAPE) {                       // Esc 取消捕获
                g_captureHotkey = false;
                return 0;
            }
            // 单独的修饰键不作为主键，继续等待
            if (vk == VK_CONTROL || vk == VK_MENU || vk == VK_SHIFT ||
                vk == VK_LWIN || vk == VK_RWIN) {
                return 0;
            }

            DWORD mods = 0;
            if (GetKeyState(VK_CONTROL) & 0x8000) mods |= MOD_CONTROL;
            if (GetKeyState(VK_MENU)    & 0x8000) mods |= MOD_ALT;
            if (GetKeyState(VK_SHIFT)   & 0x8000) mods |= MOD_SHIFT;
            if ((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) & 0x8000) mods |= MOD_WIN;

            g_captureHotkey = false;
            hotkey_apply(mods, vk);
            return 0;
        }
        if (msg == WM_KEYUP || msg == WM_SYSKEYUP || msg == WM_CHAR || msg == WM_SYSCHAR) {
            return 0;
        }
    }

    if (g_imguiReady) {
        // ImGui 后端要先看到消息（键盘/鼠标/IME），返回 true 表示已消费
        if (ImGui_ImplWin32_WndProcHandler(h, msg, wp, lp)) return 1;
    }

    switch (msg) {
    case WM_SIZE:
        if (g_d3dDevice && g_swapChain && wp != SIZE_MINIMIZED) {
            ui_destroy_rtv();
            g_swapChain->ResizeBuffers(0, (UINT)LOWORD(lp), (UINT)HIWORD(lp),
                                       DXGI_FORMAT_UNKNOWN, 0);
            ui_create_rtv();
        }
        return 0;

    case WM_GETMINMAXINFO: {           // 固定大小：面板不做响应式布局
        MINMAXINFO* mmi = (MINMAXINFO*)lp;
        const long w = (long)(kUiBaseW * g_uiScale);
        const long h = (long)(kUiBaseH * g_uiScale);
        mmi->ptMinTrackSize.x = w;
        mmi->ptMinTrackSize.y = h;
        mmi->ptMaxTrackSize.x = w;
        mmi->ptMaxTrackSize.y = h;
        return 0;
    }

    case WM_APP_SHOW_UI:                // 二次启动时由新实例投递到 UI 窗口
        ui_show();
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_CLOSE:
        ui_hide();                      // 关闭 ≠ 退出：收进托盘
        return 0;

    case WM_DESTROY:
        return 0;                       // 程序生命周期由宿主窗口决定

    case WM_SYSCOMMAND:
        if ((wp & 0xFFF0) == SC_KEYMENU) return 0;   // 屏蔽 Alt 菜单
        break;

    default:
        break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static bool ui_init() {
    // 系统 DPI：进程已是 PMv2，GetDpiForSystem 返回主显示器 DPI
    int dpi = 96;
    {
        typedef UINT (WINAPI *PFN_GETDPISYS)(void);
        HMODULE u32 = GetModuleHandleW(L"user32.dll");
        if (u32) {
            PFN_GETDPISYS p = (PFN_GETDPISYS)GetProcAddress(u32, "GetDpiForSystem");
            if (p) dpi = (int)p();
        }
    }
    g_uiScale = clampf((float)dpi / 96.0f, 1.0f, 3.0f);

    const int w = (int)(kUiBaseW * g_uiScale);
    const int h = (int)(kUiBaseH * g_uiScale);
    const int x = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
    const int y = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;

    // 面板用无边框窗口：边框与标题栏全部由 ImGui 自己画（原生 ImGui 观感），
    // WS_EX_APPWINDOW 保证它仍然有任务栏按钮，不会"只能在托盘里找"。
    g_uiWnd = CreateWindowExW(
        WS_EX_APPWINDOW, kUiClass, L"WT Snowfall",
        WS_POPUP,
        x, y, w, h,
        nullptr, nullptr, g_inst, nullptr);
    if (!g_uiWnd) return false;

    // 无边框 WS_POPUP 窗口不会自动使用窗口类里的图标，任务栏/Alt+Tab
    // 仍会显示系统默认图标。这里显式 WM_SETICON 绑定一次。
    {
        HICON big = LoadIconW(g_inst, MAKEINTRESOURCEW(IDI_APP));
        HICON sml = (HICON)LoadImageW(g_inst, MAKEINTRESOURCEW(IDI_APP),
                                      IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR);
        if (big) SendMessageW(g_uiWnd, WM_SETICON, ICON_BIG,   (LPARAM)big);
        if (sml) SendMessageW(g_uiWnd, WM_SETICON, ICON_SMALL, (LPARAM)sml);
    }

    if (!ui_create_device(g_uiWnd)) {
        DestroyWindow(g_uiWnd);
        g_uiWnd = nullptr;
        return false;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;          // 不写 imgui.ini，设置全部走注册表
    io.LogFilename = nullptr;

    ui_apply_style();
    ui_load_fonts();

    if (!ImGui_ImplWin32_Init(g_uiWnd)) return false;
    if (!ImGui_ImplDX11_Init(g_d3dDevice, g_d3dCtx)) return false;

    g_imguiReady = true;
    return true;
}

static void ui_shutdown() {
    if (g_imguiReady) {
        g_imguiReady = false;
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
    }
    if (g_uiWnd) {
        DestroyWindow(g_uiWnd);
        g_uiWnd = nullptr;
    }
    ui_release_device();
    g_uiVisible = false;
}

// =============================================================================
// [10] 托盘图标 + 全局热键
// =============================================================================
#if ENABLE_TRAY
static void copy_wstr(wchar_t* dst, size_t cap, const wchar_t* src) {
    if (!dst || cap == 0) return;
    size_t i = 0;
    for (; i + 1 < cap && src[i]; ++i) dst[i] = src[i];
    dst[i] = 0;
}

// 关键：owner 必须由调用方传入。
// 之前的写法依赖全局 g_host，但托盘是在宿主窗口的 WM_CREATE 里注册的，
// 此刻 CreateWindowExW 还没返回、g_host 仍是 nullptr，于是 tray_add 里
// "if (!g_host) return;" 直接把注册跳过了 —— 托盘图标从来没出现过。
// 这里改成显式传入窗口句柄，彻底避开初始化顺序问题。
static bool tray_add(HWND owner) {
    if (!owner) return false;

    NOTIFYICONDATAW nid;
    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize           = sizeof(nid);
    nid.hWnd             = owner;
    nid.uID              = TRAY_ICON_ID;
    nid.uFlags           = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_TRAY_CALLBACK;

    nid.hIcon = LoadIconW(g_inst, MAKEINTRESOURCEW(IDI_APP));
    if (!nid.hIcon) nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);

    copy_wstr(nid.szTip, 128, L"WT 雪花 — 双击/热键打开面板，右键菜单");

    g_trayAdded = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;

    // 记一个诊断值：排查"托盘没有图标"时，先看这个值是否为 1。
    // 0 表示 NIM_ADD 失败（通常是资源管理器未就绪，会由重试定时器继续尝试）。
    reg_write_dword(L"LastTrayOk", g_trayAdded ? 1u : 0u);

    // 首次成功注册时弹一次气泡：Win11 会把新图标塞进"隐藏的图标"溢出区，
    // 不提示的话用户会以为程序没启动（这正是之前"托盘里找不到"的直接原因）。
    if (g_trayAdded) {
        DWORD shown = 0;
        if (!reg_read_dword(L"TrayHintShown", &shown) || shown == 0) {
            NOTIFYICONDATAW info = nid;
            info.uFlags      |= NIF_INFO;
            info.dwInfoFlags  = NIIF_INFO;
            copy_wstr(info.szInfoTitle, 64, L"WT 雪花");
            copy_wstr(info.szInfo, 256, L"已驻留托盘。左键图标打开面板，右键菜单可退出。");
            Shell_NotifyIconW(NIM_MODIFY, &info);
            reg_write_dword(L"TrayHintShown", 1);
        }
    }

    return g_trayAdded;
}

static void tray_remove() {
    if (!g_host) return;
    NOTIFYICONDATAW nid;
    ZeroMemory(&nid, sizeof(nid));
    nid.cbSize = sizeof(nid);
    nid.hWnd   = g_host;
    nid.uID    = TRAY_ICON_ID;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    g_trayAdded = false;
}

static void tray_show_menu() {
    HMENU m = CreatePopupMenu();
    if (!m) return;

    AppendMenuW(m, MF_STRING | MF_DEFAULT, 4, L"打开主界面(&O)");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (g_set.enabled ? MF_CHECKED : 0), 1, L"开启雪花");
    AppendMenuW(m, MF_STRING | (g_set.enabled ? 0 : MF_CHECKED), 2, L"关闭雪花");
    AppendMenuW(m, MF_STRING | (g_set.autostart ? MF_CHECKED : 0), 5, L"开机自启动");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, 3, L"退出程序(&X)");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g_host);          // 让菜单能被正常取消
    TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_LEFTALIGN | TPM_BOTTOMALIGN,
                   pt.x, pt.y, 0, g_host, nullptr);
    PostMessageW(g_host, WM_NULL, 0, 0);  // 已知 workaround：防止菜单残留
    DestroyMenu(m);
}
#endif // ENABLE_TRAY

static void set_enabled(bool on) {
    g_set.enabled = on;
    if (!on) {
        for (size_t i = 0; i < g_layers.size(); ++i) hide_overlay(g_layers[i]);
    }
}

// =============================================================================
// [11] 帧驱动：SetTimer 33ms，单帧内完成三件事
// =============================================================================
static void tick_frame() {
    auto now = std::chrono::steady_clock::now();
    float dt = std::chrono::duration<float>(now - g_lastTick).count();
    g_lastTick = now;
    if (dt < 0.0f) dt = 0.0f;
    if (dt > MAX_FRAME_DT) dt = MAX_FRAME_DT;

    // 帧率统计（0.5s 滑动窗口，避免读数跳动）
    g_snowFrames++;
    g_snowSecsAcc += (double)dt;
    if (g_snowSecsAcc >= 0.5) {
        g_snowFps     = (float)(g_snowFrames / g_snowSecsAcc);
        g_snowFrames  = 0;
        g_snowSecsAcc = 0.0;
    }

    settings_apply_dirty();       // 把 UI 改动下发到所有粒子系统

    // (1) 枚举刷新 WT 窗口列表：新开窗口自动建层，已关闭的下面顺手回收
    EnumWindows(enum_wt_proc, 0);

    for (size_t i = 0; i < g_layers.size(); ) {
        Overlay* o = g_layers[i];

        if (!IsWindow(o->target)) {          // WT 窗口已销毁 → 销毁叠加层与资源
            destroy_layer_at(i);
            continue;
        }

        // (2) 同步位置 / 尺寸 / Z 序（拖动、缩放、最大化、最小化都靠它）
        sync_overlay(o);

        // (3) 更新粒子状态 → 逐像素抗锯齿渲染 → 提交分层表面
        if (o->shown && g_set.enabled) {
            update_flakes(o, dt);
            render_flakes(o);
            present_overlay(o);
        }
        ++i;
    }
}

// =============================================================================
// [12] 入口 / 消息循环 / 退出清理
// =============================================================================
static void enable_per_monitor_dpi() {
    // manifest 已声明 PerMonitorV2；这里再做运行时兜底，防止 manifest 未生效
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        typedef BOOL (WINAPI *PFN_SETCTX)(HANDLE);
        PFN_SETCTX p = (PFN_SETCTX)GetProcAddress(u32, "SetProcessDpiAwarenessContext");
        if (p) {
            p((HANDLE)-4);      // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
            return;
        }
    }
    HMODULE shcore = LoadLibraryW(L"shcore.dll");
    if (shcore) {
        typedef HRESULT (WINAPI *PFN_SETAWARE)(int);
        PFN_SETAWARE p = (PFN_SETAWARE)GetProcAddress(shcore, "SetProcessDpiAwareness");
        if (p) p(2);            // PROCESS_PER_MONITOR_DPI_AWARE
        FreeLibrary(shcore);
        return;
    }
    SetProcessDPIAware();
}

static bool register_classes() {
    WNDCLASSEXW wc;

    const HICON hIconBig = LoadIconW(g_inst, MAKEINTRESOURCEW(IDI_APP));
    const HICON hIconSm  = (HICON)LoadImageW(g_inst, MAKEINTRESOURCEW(IDI_APP),
                                             IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR);

    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = overlay_proc;
    wc.hInstance     = g_inst;
    wc.lpszClassName = kOverlayClass;
    if (!RegisterClassExW(&wc)) return false;

    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = host_proc;
    wc.hInstance     = g_inst;
    wc.lpszClassName = kHostClass;
    wc.hIcon         = hIconBig;
    wc.hIconSm       = hIconSm;
    if (!RegisterClassExW(&wc)) return false;

    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = ui_proc;
    wc.hInstance     = g_inst;
    wc.lpszClassName = kUiClass;
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon         = hIconBig;      // 任务栏 / Alt+Tab 用大图标
    wc.hIconSm       = hIconSm;
    if (!RegisterClassExW(&wc)) return false;

    return true;
}

static void shutdown_all() {
    if (g_hTick) { CloseHandle(g_hTick); g_hTick = nullptr; }
    if (g_host) {
#if ENABLE_HOTKEY
        UnregisterHotKey(g_host, HOTKEY_ID);
        UnregisterHotKey(g_host, HOTKEY_UI_ID);
#endif
    }
#if ENABLE_TRAY
    tray_remove();
#endif
    settings_save();                      // 退出前落盘

    free_all_layers();                    // 销毁所有叠加层，释放 DIB 与粒子内存
    ui_shutdown();                        // 释放 D3D 设备与 ImGui 上下文

    if (g_screenDC) { ReleaseDC(nullptr, g_screenDC); g_screenDC = nullptr; }

    if (g_host) {
        HWND h = g_host;
        g_host = nullptr;
        DestroyWindow(h);
    }
    if (g_mutex) { CloseHandle(g_mutex); g_mutex = nullptr; }
}

// 宿主隐藏窗口：只负责收定时器、热键、托盘消息，永远不显示
static LRESULT CALLBACK host_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_taskbarCreatedMsg && msg == g_taskbarCreatedMsg) {
#if ENABLE_TRAY
        tray_add(h);                // explorer 重启后重建托盘图标
#endif
        return 0;
    }

    switch (msg) {
    case WM_CREATE:
        g_taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");
#if ENABLE_TRAY
        // 开机自启时资源管理器可能还没就绪，NIM_ADD 会失败；
        // 失败就挂个定时器重试，直到成功为止（最多重试约 30s）。
        if (!tray_add(h)) SetTimer(h, TIMER_TRAY_ID, 1500, nullptr);
#endif
#if ENABLE_HOTKEY
        RegisterHotKey(h, HOTKEY_ID, MOD_NOREPEAT, HOTKEY_VK);
#endif
        return 0;

    case WM_TIMER:
#if ENABLE_TRAY
        if (wp == TIMER_TRAY_ID) {
            if (tray_add(h)) KillTimer(h, TIMER_TRAY_ID);
            return 0;
        }
#endif
        // 帧节拍已改由等待定时器驱动（见 tick_timer_*），此处只作兜底兼容
        if (wp == TIMER_FRAME_ID) tick_frame();
        return 0;

#if ENABLE_HOTKEY
    case WM_HOTKEY:
        if (wp == HOTKEY_ID) {                  // F12：雪花总开关
            set_enabled(!g_set.enabled);
            g_settingsDirty = true;
        } else if (wp == HOTKEY_UI_ID) {        // 用户自定义：显示/隐藏面板
            if (g_uiVisible) ui_hide(); else ui_show();
        }
        return 0;
#endif

#if ENABLE_TRAY
    case WM_TRAY_CALLBACK:
        if (LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_CONTEXTMENU) {
            tray_show_menu();
        } else if (LOWORD(lp) == WM_LBUTTONUP || LOWORD(lp) == WM_LBUTTONDBLCLK) {
            ui_show();                          // 单击即可唤出面板
        }
        return 0;
#endif

    case WM_APP_SHOW_UI:            // 第二次启动实例时唤起主界面
        ui_show();
        return 0;

    case WM_COMMAND: {
        const WORD id = LOWORD(wp);
        if (id == 1) { set_enabled(true);  g_settingsDirty = true; return 0; }
        if (id == 2) { set_enabled(false); g_settingsDirty = true; return 0; }
        if (id == 3) { DestroyWindow(h);                            return 0; }
        if (id == 4) { ui_show();                                   return 0; }
        if (id == 5) {
            g_set.autostart = !g_set.autostart;
            autostart_apply(g_set.autostart);
            g_settingsDirty = true;
            return 0;
        }
        return 0;
    }

    // 关机 / 注销 / 重启：系统会在广播这条消息后直接结束本进程，
    // 走不到正常的消息循环退出路径，必须在这里先把设置落盘。
    case WM_QUERYENDSESSION:
        settings_save();
        return TRUE;

    case WM_ENDSESSION:
        settings_save();
        return 0;

    case WM_CLOSE:
        DestroyWindow(h);
        return 0;

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;

    default:
        break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// -----------------------------------------------------------------------------
// 帧节拍：高精度等待定时器
// -----------------------------------------------------------------------------
// 旧方案用 SetTimer(33ms) 驱动，受系统默认 15.6ms 定时器分辨率限制，
// 实际间隔会在 31/47ms 之间抖动，这是"看着不流畅"的主因之一。
// 这里改用等待定时器：
//   - Win10 1803+ 用 CREATE_WAITABLE_TIMER_HIGH_RESOLUTION，可达 1ms 级精度，
//     且不需要 timeBeginPeriod 抬高全局时钟分辨率（更省电）；
//   - 老系统退回普通等待定时器 + timeBeginPeriod(1)。
// 主循环用 MsgWaitForMultipleObjects 同时等"下一帧"和"窗口消息"，
// 依然是单线程，不引入任何工作线程。
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

static bool tick_timer_create() {
    g_hTick = CreateWaitableTimerExW(nullptr, nullptr,
                                     CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                     TIMER_ALL_ACCESS);
    if (g_hTick) return true;

    g_hTick = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    if (g_hTick) timeBeginPeriod(1);     // 老系统兜底：临时抬高时钟分辨率
    return g_hTick != nullptr;
}

// 按"绝对到期时刻"装订定时器。
// 若像最初那样每帧固定等 1/fps，实际周期会变成 1/fps + 本帧渲染耗时（~2ms），
// 目标 60FPS 只能跑出 52FPS。这里传入下一帧的绝对时刻，只等剩余时间，
// 渲染耗时被自动扣除，误差也不会逐帧累积。
static void tick_timer_arm_until(std::chrono::steady_clock::time_point due) {
    if (!g_hTick) return;

    const auto   now    = std::chrono::steady_clock::now();
    double       remain = std::chrono::duration<double>(due - now).count();
    if (remain < 0.0002) remain = 0.0002;   // 下限 200µs，避免 0 或负值
    if (remain > 1.0)    remain = 1.0;

    LARGE_INTEGER li;
    li.QuadPart = -(LONGLONG)(remain * 10000000.0);   // 100ns 单位
    SetWaitableTimer(g_hTick, &li, 0, nullptr, nullptr, FALSE);
}

int APIENTRY wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
    g_inst = inst;

    // DPI：manifest 为第一优先，运行时 API 作兜底
    enable_per_monitor_dpi();

    // 单实例：第二次启动不重复挂载叠加层，而是唤起已有实例的主界面
    g_mutex = CreateMutexW(nullptr, TRUE, L"Local\\WtSnowOverlay_SingleInstance");
    if (g_mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = FindWindowW(kUiClass, nullptr);
        if (other) PostMessageW(other, WM_APP_SHOW_UI, 0, 0);
        CloseHandle(g_mutex);
        g_mutex = nullptr;
        return 0;
    }

    settings_load();                 // 参数与自启状态来自注册表

    // 诊断：记录本次启动时刻与累计启动次数。
    // "开机没自启动"时，只要看 LastStartAt 有没有随重启更新，就能区分
    // 是"根本没被拉起"还是"被拉起了但立刻退出"。
    {
        FILETIME ft;
        GetSystemTimePreciseAsFileTime(&ft);
        ULARGE_INTEGER u;
        u.LowPart  = ft.dwLowDateTime;
        u.HighPart = ft.dwHighDateTime;
        const DWORD nowSec = (DWORD)(u.QuadPart / 10000000ULL - 11644473600ULL);

        DWORD started = 0;
        reg_read_dword(L"StartCount", &started);
        reg_write_dword(L"StartCount",  started + 1);
        reg_write_dword(L"LastStartAt", nowSec);
    }

    // 程序被移动过时，把自启路径刷新为新位置，避免开机启动指向旧目录
    if (g_set.autostart) autostart_apply(true);

    // 屏幕 DC 全程复用：UpdateLayeredWindow 的 hdcDst 每次都要求是屏幕 DC
    g_screenDC = GetDC(nullptr);
    if (!g_screenDC) { shutdown_all(); return 0; }

    if (!register_classes()) { shutdown_all(); return 0; }

    g_host = CreateWindowExW(WS_EX_TOOLWINDOW, kHostClass, L"WT Snow Overlay",
                             WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    if (!g_host) { shutdown_all(); return 0; }

    // UI 初始化失败不致命：退化为"纯托盘 + 上次参数"模式，雪花照常工作
    ui_init();

    // 注册用户自定义的面板热键（失败也不影响托盘/双击唤起）
    if (g_set.hkVk) hotkey_apply(g_set.hkMod, g_set.hkVk);

    g_lastTick = std::chrono::steady_clock::now();
    if (!tick_timer_create()) { shutdown_all(); return 0; }
    tick_frame();                       // 先跑一帧，启动即可见雪花

    bool running = true;

    int  fps    = clampi(g_set.fps, LIM_FPS_MIN, LIM_FPS_MAX);
    auto period = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                      std::chrono::duration<double>(1.0 / (double)fps));
    auto nextDue = std::chrono::steady_clock::now();

    while (running) {
        tick_timer_arm_until(nextDue);

        // 同时等待"下一帧到期"与"有窗口消息"，任一满足即返回
        const DWORD w = MsgWaitForMultipleObjects(1, &g_hTick, FALSE, INFINITE, QS_ALLINPUT);

        if (w == WAIT_OBJECT_0) {
            tick_frame();

            // 帧率可能刚被 UI 改过：立即重算周期，并从"现在"重新起算，
            // 避免改成高帧率后为了追赶旧节奏而连发一串补帧
            const int newFps = clampi(g_set.fps, LIM_FPS_MIN, LIM_FPS_MAX);
            if (newFps != fps) {
                fps    = newFps;
                period = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                             std::chrono::duration<double>(1.0 / (double)fps));
                nextDue = std::chrono::steady_clock::now();
            }

            nextDue += period;
            const auto now = std::chrono::steady_clock::now();
            if (nextDue < now - period * 4) nextDue = now;   // 落后过多则丢弃积压
        } else if (w == WAIT_OBJECT_0 + 1) {
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) { running = false; break; }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        } else {
            running = false;            // WAIT_FAILED / 定时器被销毁
        }

        // UI 帧独立节流：最多约 60FPS，避免高帧率时把 CPU 全花在面板上
        if (running && g_uiVisible) {
            const auto now = std::chrono::steady_clock::now();
            const auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 now - g_lastUiRender).count();
            if (gap >= UI_FRAME_INTERVAL_MS) {
                g_lastUiRender = now;
                ui_render();
            }
        }
    }

    shutdown_all();                     // 退出：销毁全部叠加层，零泄漏
    return 0;
}
