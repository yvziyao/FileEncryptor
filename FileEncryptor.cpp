#define _CRT_SECURE_NO_WARNINGS

#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <vector>
#include <string>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <ctime>
#include "resource.h"
#include "app_settings.h"
#include "winui_password.h"
#include "update_check.h"   // 启动时清理更新残留
#include "winui_dialog.h"
#include "ui_theme.h"
#include "FileEncryptor_helpers.h"

// 圆角/主题绘制统一由 ui_theme 提供（基于 Direct2D），此处不再单独持有 D2D/DWrite 资源
#include <thread>
#include <atomic>
#include <functional>
#include <mutex>
#include <deque>

#pragma comment(lib, "Comdlg32.lib")
#pragma comment(lib, "User32.lib")
#pragma comment(lib, "Ws2_32.lib")
#pragma comment(lib, "Crypt32.lib")
#pragma comment(lib, "Advapi32.lib")
#pragma comment(lib, "Comctl32.lib")
#pragma comment(lib, "Comdlg32.lib")
#pragma comment(lib, "Ole32.lib")
#pragma comment(lib, "Shell32.lib")

// 强制使用 Windows 子系统（GUI），避免产生控制台
#pragma comment(linker, "/SUBSYSTEM:Windows")

// ---------- 全局变量 ----------
HWND g_hBtn1 = NULL;
HWND g_hBtn2 = NULL;
HWND g_hBtn3 = NULL;    // 安全删除
HWND g_hLangBtn = NULL; // 右上角：设置（齿轮图标；控件 ID 5）
bool g_hoverBtn[8] = {};      // 下标 = 控件 ID，鼠标是否悬停在该按钮上
// 有文件正被拖到「安全删除」按钮上：此时按钮高亮，文字变成「松开删除」
static bool g_dropOnDelete = false;
bool g_trackingMouse = false;
// 进度条改为自绘（标准 PROGRESS 控件做不出“绿色 + 白色扫光”的效果）
static bool      g_progVisible = false;
static ULONGLONG g_progStartTick = 0;   // 本次进度开始时刻，用于估算剩余时间
static float     g_sheenX = 0.0f;       // 高光当前位置（相对进度条宽度的比例 0..1）
static double    g_progShown = 0.0;     // 进度条当前显示值 0..100
static double    g_progTarget = 0.0;    // 进度条目标值 0..100
// 剩余时间文案做节流：数字本身在抖动，每半秒才更新一次
static std::wstring g_etaText;
static ULONGLONG    g_etaLastTick = 0;
std::atomic<bool> g_workerRunning(false);
// 关闭时选择了“后台运行”：窗口隐藏继续处理，任务结束后自动退出
static bool g_runInBackground = false;
static bool g_pendingBackgroundExit = false;   // 后台任务已结束，等弹窗关掉再退出
// 主窗口句柄
HWND g_mainWnd = NULL;

// 语言控制
bool g_langEnglish = false; // false = 中文, true = English
void UpdateLanguageUI();

// 进度条上方显示的信息：文件名（只有名字，放不下时省略号）与完整路径（tooltip 用）
static std::wstring g_progFileName;
static std::wstring g_progFilePath;
// 长文件名的 tooltip（TTF_TRACK 手工控制显示/隐藏，见 UpdateFileNameTooltip）
static HWND g_tipWnd = NULL;
static bool g_tipActive = false;
static std::wstring g_tipText;
// 任务队列计数：已完成 / 总数
static std::atomic<int> g_tasksDone(0);      // 已完成
static std::atomic<int> g_taskRunning(0);    // 1 = 有任务正在执行（这部分原先没被计进总数）


// 自定义消息
#define WM_APP_SHOW_PROGRESS (WM_APP + 2)
#define WM_APP_UPDATE_PROGRESS (WM_APP + 3)
#define WM_APP_SHOW_MESSAGE  (WM_APP + 4)
#define WM_APP_ASK_OUTPUT_PATH (WM_APP + 5)
#define WM_APP_BACKGROUND_DONE (WM_APP + 6)   // “后台运行”的任务已结束，可以退出
#define WM_APP_TRAY            (WM_APP + 7)   // 托盘图标回调
#define WM_APP_SET_FILE        (WM_APP + 8)   // 正在处理的文件名（进度条上方显示）
#define WM_APP_QUEUE_CHANGED   (WM_APP + 9)   // 队列计数变化，刷新显示
#define WM_APP_SECURE_DELETE_DROP (WM_APP + 10)  // 有文件被拖到「安全删除」按钮上并松开
#define WM_APP_LAUNCH          (WM_APP + 11)  // 命令行 / 右键菜单带进来的请求
#define TIMER_BG_EXIT          2              // 等弹窗关闭后再退出后台进程

// “每次都询问”输出位置时，工作线程请求 UI 线程弹一次保存对话框
struct AskOutputPath {
    std::wstring suggested;
    std::wstring result;
    bool cancelled = false;
    HANDLE done = nullptr;   // 自动重置事件
};

// 进度状态：按字节统计“所有待处理文件”的整体进度
std::atomic<uint64_t> g_progTotalBytes(0);  // 本次任务所有输入文件字节总数
std::atomic<uint64_t> g_progDoneBytes(0);   // 已完整处理完的文件字节累计
std::atomic<uint64_t> g_progFileTotal(0);   // 当前文件总字节
std::atomic<uint64_t> g_progFileDone(0);    // 当前文件已处理字节

// 前置声明（在 FileEncryptor 方法中使用）
static void ShowProgressBar(bool show);
static void SetProgressFraction(double overall);
static void ProgressReset(uint64_t totalBytes);
static void ProgressBeginFile(uint64_t fileBytes);
static void ProgressAdd(uint64_t bytes);
// 直接设定本文件已完成的工作量（用于把共用实现上报的字节数归一化）
static void ProgressSetFile(uint64_t doneBytes);
static void ProgressEndFile();
static void ProgressFinish();
static void CollectFilesRecursive(const std::wstring& path, std::vector<std::wstring>& out);
// 主窗口布局/tooltip 辅助（定义在窗口布局一节）
static std::wstring FileNameOf(const std::wstring& p);
static void HideFileNameTooltip();
// ---------- 系统托盘 ----------
// 窗口隐藏到后台时用户完全看不到任务状态，所以放一个托盘图标：
// 悬停显示当前进度，左键恢复窗口，右键可显示/退出。
#define TRAY_ICON_ID 1
static bool g_trayAdded = false;

static void TraySetTip(const std::wstring& tip) {
    if (!g_trayAdded || !g_mainWnd) return;
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_mainWnd;
    nid.uID = TRAY_ICON_ID;
    nid.uFlags = NIF_TIP;
    wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

static void TrayAdd() {
    if (g_trayAdded || !g_mainWnd) return;
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_mainWnd;
    nid.uID = TRAY_ICON_ID;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_APP_TRAY;
    nid.hIcon = LoadIconW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(IDI_APPICON));
    wcsncpy_s(nid.szTip, tr(L"文件加密工具 — 正在后台处理…",
                            L"File Encryptor - running in background...").c_str(), _TRUNCATE);
    if (Shell_NotifyIconW(NIM_ADD, &nid)) g_trayAdded = true;
}

static void TrayRemove() {
    if (!g_trayAdded || !g_mainWnd) return;
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_mainWnd;
    nid.uID = TRAY_ICON_ID;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    g_trayAdded = false;
}

// 从托盘恢复窗口（恢复后不再自动退出）
static void RestoreFromTray(HWND hWnd) {
    g_runInBackground = false;
    TrayRemove();
    ShowWindow(hWnd, SW_SHOW);
    ShowWindow(hWnd, SW_RESTORE);
    SetForegroundWindow(hWnd);
    InvalidateRect(hWnd, NULL, FALSE);
}
static void SecureDeleteFile(const std::wstring& wPath, int passes,
                             const std::function<void(uint64_t)>& onProgress = {});

// 防暴力破解策略：加密时写入文件头，由解密方读取并执行
// （定义放在这里，因为下面几个前置声明要用到）
enum class ProtectionAction { Delete = 0, Lock = 1 };

struct Protection {
    bool             enabled = false;
    int              maxTries = 3;                  // 1..9999
    ProtectionAction action = ProtectionAction::Delete;
    int              lockDays = 7;                  // 0..3650
};

static void StartProcessing(std::vector<std::wstring> files,
                            std::vector<std::string> perFilePasswords,
                            std::string singlePassword,
                            std::vector<Protection> perFileProts,
                            Protection singleProt,
                            std::wstring decoyFile = std::wstring(),
                            std::string  decoyPwd = std::string());
static void ShowUiMessage(HWND owner, UiIcon icon, const std::wstring& caption,
                          const std::wstring& text, bool topmost);
static void ShowSettingsDialog(HWND owner);
static LRESULT HandleAskOutputPath(HWND hWnd, LPARAM lParam);
static std::wstring PasswordSubtitle(const std::wstring& file, size_t index, size_t total);

// 收集密码的结果
enum class PwdCollect { Ok, Cancelled, Blocked };

// ==================== 资源管理器右键菜单：启动请求 ====================
// 类型定义放在这里（而不是 WinMain 旁边），因为 WndProc 的 WM_COPYDATA 要用到。
enum class LaunchKind { None = 0, Encrypt = 1, SecureDelete = 2, Decrypt = 3 };

struct LaunchRequest {
    LaunchKind kind = LaunchKind::None;
    std::vector<std::wstring> files;
};

static const DWORD kLaunchCopyDataId = 0x46452E31;   // FE.1

// 拖放 / 启动请求共用的暂存（都在主线程操作，但转发时可跨线程到达）
static std::mutex                g_dropMutex;
static std::vector<std::wstring> g_droppedForDelete;
static std::vector<std::wstring> g_pendingLaunch;   // 主窗口建好之前的启动参数
static int                       g_pendingKind = 0;
static bool                      g_hasPendingLaunch = false;

// WM_DROPFILES 用的内存布局。
// 不直接用 shellapi.h 的 DROPFILES：不同 SDK 版本里的可见性不一致，自己定义更稳。
struct DropFilesHeader {
    DWORD pFiles;   // 文件列表相对本结构起点的字节偏移
    POINT pt;
    BOOL  fNC;
    BOOL  fWide;    // TRUE = 宽字符路径
};

// 安全删除：先弹二次确认，用户点是才真正入队
static void ConfirmAndSecureDelete(HWND owner, std::vector<std::wstring> files);
static void StartSecureDelete(std::vector<std::wstring> files, int passes);
// 定义在 WinMain 附近，这里先声明供 WM_COPYDATA 使用
static bool UnpackLaunch(const BYTE* data, DWORD size, LaunchRequest& out);
// 同样定义在 WinMain 附近；设置对话框保存后要立即应用右键菜单开关
static void ApplyShellMenuSetting();

// 把文件列表合成一个 HDROP 投给主窗口的 WM_DROPFILES。
// 这样右键菜单的「加密」和直接拖放走的是**完全同一条**流程，不会漂移。
// 接收方会调用 DragFinish 释放这块内存，所以所有权一并交出去。
static void PostFilesAsDrop(HWND hWnd, const std::vector<std::wstring>& files) {
    if (files.empty()) return;
    size_t chars = 1;                                  // 结尾双 \0
    for (const auto& f : files) chars += f.size() + 1;
    const size_t bytes = sizeof(DropFilesHeader) + chars * sizeof(wchar_t);

    HGLOBAL hMem = GlobalAlloc(GHND, bytes);
    if (!hMem) return;
    BYTE* base = (BYTE*)GlobalLock(hMem);
    if (!base) { GlobalFree(hMem); return; }

    DropFilesHeader* df = (DropFilesHeader*)base;
    df->pFiles = sizeof(DropFilesHeader);
    df->fWide = TRUE;
    wchar_t* p = (wchar_t*)(base + sizeof(DropFilesHeader));
    for (const auto& f : files) {
        memcpy(p, f.c_str(), (f.size() + 1) * sizeof(wchar_t));
        p += f.size() + 1;
    }
    *p = L'\0';
    GlobalUnlock(hMem);

    PostMessageW(hWnd, WM_DROPFILES, (WPARAM)hMem, 0);
}

// 右键多选时资源管理器会**为每个文件各启动一个进程**，转发过来的请求会密集到达。
// 用一个短定时器把它们合并，这样只弹**一次**确认框、只建**一个**任务。
#define TIMER_LAUNCH_GROUP  3
#define LAUNCH_DEBOUNCE_MS  400

static std::vector<std::wstring> g_launchFiles;
static int                       g_launchKind = 0;

// 收集一批启动请求；定时器到点后才真正处理
static void QueueLaunchFiles(HWND hWnd, const std::vector<std::wstring>& files, int kind) {
    if (files.empty()) return;
    {
        std::lock_guard<std::mutex> lk(g_dropMutex);
        if (g_launchFiles.empty()) g_launchKind = kind;   // 类型以第一批为准
        for (const auto& f : files) g_launchFiles.push_back(f);
    }
    // 每来一个请求就重置定时器，直到不再有新进程到来
    SetTimer(hWnd, TIMER_LAUNCH_GROUP, LAUNCH_DEBOUNCE_MS, NULL);
}

// 处理命令行 / 右键菜单进来的请求
static void DispatchLaunch(HWND hWnd, const std::vector<std::wstring>& files, int kind) {
    if (files.empty()) return;
    // 从托盘/最小化恢复，确认框才看得见
    if (IsIconic(hWnd)) ShowWindow(hWnd, SW_RESTORE);
    ShowWindow(hWnd, SW_SHOW);
    SetForegroundWindow(hWnd);

    if (kind == 2) {                 // --secure-delete
        ConfirmAndSecureDelete(hWnd, files);
        return;
    }

    // 加密 / 解密 / 未指定：都走拖放流程（它自己按 .enc 后缀判定方向）。
    // 但用户显式指定了方向时，把方向不符的文件挑掉，免得把 .enc 又加密一次。
    std::vector<std::wstring> keep;
    keep.reserve(files.size());
    for (const auto& f : files) {
        const bool isEnc = f.size() >= 4 && f.substr(f.size() - 4) == L".enc";
        if (kind == 1 && isEnc)  continue;   // --encrypt 只处理普通文件
        if (kind == 3 && !isEnc) continue;   // --decrypt 只处理 .enc
        keep.push_back(f);
    }
    if (keep.empty()) {
        ShowUiMessage(hWnd, UiIcon::Warning, tr(L"没有可处理的文件", L"Nothing to process"),
                      kind == 3
                         ? tr(L"选中的文件都不是加密文件（.enc）。", L"None of the selected files is an encrypted (.enc) file.")
                         : tr(L"选中的文件都是加密文件（.enc），请用解密。",
                              L"The selected files are already encrypted (.enc); use decrypt instead."),
                      false);
        return;
    }
    PostFilesAsDrop(hWnd, keep);
}

// 加密前收集密码，同时让用户配置该文件的防暴力破解策略
static bool CollectEncryptPassword(HWND owner, const std::wstring& subtitle,
                                   std::string& outPwd, Protection& outProt,
                                   bool allowProtection,
                                   bool allowDecoy = false,
                                   std::wstring* outDecoyFile = nullptr,
                                   std::string* outDecoyPwd = nullptr);
// 解密前收集密码：受保护文件会显示剩余次数，输错则扣减并重新弹框。
// blockedMsg 在返回 Blocked 时给出原因（锁定中 / 次数用尽）。
static PwdCollect CollectDecryptPassword(HWND owner, const std::wstring& file,
                                         std::string& outPwd, std::wstring& blockedMsg);

// ---------- 任务清单 ----------
// 批量处理时主窗口可以展开一张清单：看得见还有几个、大概还要多久、
// 能单独放弃某一条，也能拖动调整尚未开始的顺序。
enum class TaskKind { Encrypt = 0, Decrypt = 1, SecureDelete = 2 };

struct TaskMeta {
    uint64_t                  id;
    TaskKind                  kind;
    std::wstring              label;
    int                       fileCount;
    uint64_t                  bytes;      // 整批的总工作量
    int                       passes;    // 覆写趟数（安全删除为 1+deletePasses，其它为 1）
    std::vector<std::wstring> files;      // 清单按文件逐行展示
    std::vector<uint64_t>     fileBytes;  // 与 files 一一对应
};

// 一次加/解密任务。多次提交时进入队列，由同一个 worker 顺序处理，
// 因此“有任务在跑时再次创建任务”不再报错，而是排队等待。
struct TaskRequest {
    std::vector<std::wstring> files;
    std::vector<std::string>  perFilePasswords;
    std::string               singlePassword;
    std::vector<Protection>   perFileProts;
    Protection                singleProt;
    std::wstring              decoyFile;
    std::string               decoyPwd;
    // 「安全删除」任务：不解密、不加密，只按 deletePasses 覆写删除。
    // 复用同一个队列，因此批量、进度条、后台托盘、队列计数全部自动具备。
    bool                      isSecureDelete = false;
    int                       deletePasses = 0;
    // 删除文件夹时：里面的文件删完后，这些目录也要一并移除（自底向上）
    std::vector<std::wstring> dirsToRemove;
    // 给任务清单用的展示信息
    TaskMeta                  meta;
};

// 待处理任务队列（std::deque 由 g_queueMutex 保护）。
// 放在 TaskRequest 之后：它要用到这个类型。
static std::mutex g_queueMutex;
static std::deque<TaskRequest> g_taskQueue;

// 运行中任务的信息（由 g_queueMutex 保护）：清单第一项
static TaskMeta g_runningMeta;
static bool     g_runningMetaValid = false;
static std::atomic<uint64_t> g_taskSeq(1);
// 放弃当前任务：进度回调里抛出 TaskCancelled，加密/解密/覆写三层都能立刻停下
static std::atomic<int> g_cancelCurrent(0);
struct TaskCancelled {};
static void ThrowIfCancelled() { if (g_cancelCurrent.load() != 0) throw TaskCancelled{}; }
// 当前正在处理的任务内的文件下标（-1 = 没在跑）；清单用它区分"进行中"和"等待"
static std::atomic<int> g_runningFileIndex(-1);
// 运行中任务的「剩余文件处理顺序」：队首是下一个要处理的下标。
// 用户拖动排序 / 点 ✕ 跳过都只改这个表，worker 每轮从队首取，
// 所以运行中批次里剩下的文件也能实时重排、实时跳过。
static std::mutex g_orderMutex;
static std::vector<int> g_runOrder;
static uint64_t g_runOrderTask = 0;

static void BeginFileOrder(uint64_t taskId, size_t n) {
    std::lock_guard<std::mutex> lk(g_orderMutex);
    g_runOrderTask = taskId;
    g_runOrder.clear();
    g_runOrder.reserve(n);
    for (size_t i = 0; i < n; ++i) g_runOrder.push_back((int)i);
}

// 取下一个要处理的文件下标；-1 表示这一批已经全部处理/被跳过
static int NextFileIndex() {
    std::lock_guard<std::mutex> lk(g_orderMutex);
    if (g_runOrder.empty()) return -1;
    const int idx = g_runOrder.front();
    g_runOrder.erase(g_runOrder.begin());
    return idx;
}

// 停到这一批结束（异常退出时也要把顺序表清空，避免影响下一批）
static void EndFileOrder() {
    std::lock_guard<std::mutex> lk(g_orderMutex);
    g_runOrder.clear();
    g_runOrderTask = 0;
}

// 清单视图状态（只在 UI 线程读写）
static bool g_taskListExpanded = false;
static int  g_taskScroll = 0;        // 清单滚动：第一条可见行的下标
static int  g_taskRowsApplied = -1;   // 上一次布局时清单显示的行数（变化时要同步窗口高度）
static int  g_taskDropRow = -1;      // 拖动排序的目标行（-1 = 无），用来画插入位置的粗线
static int  g_taskHotRow = -1;        // 悬停 / 拖动经过的行
static int  g_taskHotCancel = -1;     // 悬停的「放弃」按钮所在行
static bool g_taskHotToggle = false;  // 悬停在小三角上
static bool g_taskDragActive = false;
static int  g_taskDragFrom = -1;

// 投递到主线程显示的提示框负载
struct UiMessagePayload {
    UiIcon icon;
    std::wstring caption;
    std::wstring text;
    bool topmost;
};

// UTF-8 <-> UTF-16 辅助
static std::wstring utf8_to_wstring(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), NULL, 0);
    if (len == 0) return {};
    std::wstring w; w.resize(len);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], len);
    return w;
}

// 智能转换：优先尝试将窄字符串按 UTF-8 解码；若失败则按当前 ANSI 代码页解码
// 将当前 ANSI 多字节字符串转换为宽字符串（根据系统区域设置）
static std::wstring ansi_to_wstring(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_ACP, 0, s.c_str(), (int)s.size(), NULL, 0);
    if (len == 0) return {};
    std::wstring w; w.resize(len);
    MultiByteToWideChar(CP_ACP, 0, s.c_str(), (int)s.size(), &w[0], len);
    return w;
}

// 智能转换：优先尝试将窄字符串按 UTF-8 解码；若失败则按当前 ANSI 代码页解码
static std::wstring narrow_to_wstring(const std::string& s) {
    if (s.empty()) return {};
    // 先尝试 UTF-8
    int lenUtf8 = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), (int)s.size(), NULL, 0);
    if (lenUtf8 > 0) {
        std::wstring w; w.resize(lenUtf8);
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], lenUtf8);
        return w;
    }
    // 回退到 ANSI
    return ansi_to_wstring(s);
}

// ---------- 密码对话框 ----------
// 历史实现是一个资源模板对话框（IDD_PASSWORD_DIALOG）并且在 x64 配置下会
// 再启动一个自身进程来显示，导致无法跟随语言与主题切换。
// 现在统一交给进程内的 WinUI 3 风格自绘对话框层（winui_dialog.cpp）。
bool ShowPasswordDialog(HWND hWnd, std::string& password, bool confirm,
                        const std::wstring& subtitle = std::wstring(),
                        bool showProtection = false,
                        UiProtection* ioProt = nullptr,
                        int remainTries = -1,
                        bool showDecoy = false,
                        bool* ioUseDecoy = nullptr,
                        bool* ioGenerated = nullptr,
                        const std::string& initialPassword = std::string(),
                        bool initialGenerated = false) {
    return ShowPasswordDialogWinUI(hWnd, password, confirm, subtitle,
                                   showProtection, ioProt, remainTries,
                                   showDecoy, ioUseDecoy, ioGenerated,
                                   initialPassword, initialGenerated);
}


// ---------- 加密核心类 ----------
// 文件格式 v2（AES-256-GCM，与 CLI 版完全一致）：
//   0  magic[8]      "FENC\r\n\x1a\n"
//   8  version[1]    = 2
//   9  flags[1]      bit0 启用防暴力破解, bit1 模式(0=永久删除, 1=限时锁定)
//  10  iterations[4] PBKDF2-HMAC-SHA256 迭代次数（小端），即“加密强度”
//  14  maxTries[2]   允许的错误尝试次数
//  16  lockDays[2]   限时锁定模式下的锁定时长（天）
//  18  salt[16]
//  34  iv[12]        GCM 推荐 96-bit nonce
//  46  verifier[8]   密码验证标签（快速判断密码对错，无需解密正文）
//  54  remaining[2]  ← 可变（每次解密失败 -1）
//  56  lockUntil[8]  ← 可变（Unix 秒，0 = 未锁定）
//  64  ciphertext[N] 与明文等长（GCM 是流模式，无需填充）
//  末尾 tag[16]      GCM 认证标签
//
// 偏移 8..54 作为 AAD 参与认证，保护策略无法被篡改后关闭；
// 偏移 54..64 需在无正确密码时可写，故不参与认证。
// 只支持 v2；历史格式（v1 / 最旧的 CBC）不再读取。
//
// 从加密文件头读出的保护状态
struct FileProtState {
    bool     isV2 = false;
    bool     isProtected = false;
    ProtectionAction action = ProtectionAction::Delete;
    int      maxTries = 0;
    int      remaining = 0;
    int      lockDays = 0;
    uint64_t lockUntil = 0;                         // Unix 秒，0 = 未锁定
};

// 快速校验密码的结果
enum class ProtVerify { Ok, Wrong, Unavailable };

// 把剩余秒数格式化成“X 天 Y 小时 Z 分钟”，用于锁定期提示
static std::wstring FormatDuration(uint64_t seconds) {
    const uint64_t days = seconds / 86400;
    const uint64_t hours = (seconds % 86400) / 3600;
    const uint64_t mins = (seconds % 3600) / 60;
    std::wstring s;
    if (days > 0)  s += std::to_wstring(days) + tr(L" 天 ", L"d ");
    if (hours > 0) s += std::to_wstring(hours) + tr(L" 小时 ", L"h ");
    if (days == 0 && mins > 0) s += std::to_wstring(mins) + tr(L" 分钟", L"min");
    if (s.empty()) s = tr(L"不到 1 分钟", L"less than a minute");
    while (!s.empty() && s.back() == L' ') s.pop_back();
    return s;
}

// 文件格式（magic / 头部布局 / 偏移 / 标志位 / AAD 范围 / verifier 标签 /
// 字节序读写）统一定义在 file_format.h，与 CLI 共用同一份实现 —— 避免两份漂移。
// 注意：这里**不要** using namespace fe —— GUI 自己有 Protection / FormatDuration
// 等同名符号，放开命名空间会撞名。所有共用实现一律显式写 fe::。
#include "file_format.h"
#include "file_crypto.h"   // 加解密核心的唯一实现（与 CLI 共用）
// 取文件字节数；失败返回 0
static uint64_t FileSizeOfPath(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER li = {};
    const bool ok = GetFileSizeEx(h, &li) && li.QuadPart > 0;
    CloseHandle(h);
    return ok ? (uint64_t)li.QuadPart : 0;
}

class FileEncryptor {
private:
    struct HandleGuard {
        HANDLE h;
        explicit HandleGuard(HANDLE x) : h(x) {}
        ~HandleGuard() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
        HandleGuard(const HandleGuard&) = delete;
        HandleGuard& operator=(const HandleGuard&) = delete;
    };

    // 格式常量与字节序读写见文件作用域的 file_format.h（与 CLI 共用）


    // 密钥派生 / verifier 计算已统一到 file_crypto.cpp，这里不再保留副本

    static void DecryptImpl(const std::wstring& input_path, const std::wstring& out_path,
                            const std::string& password);

public:
    // ---- 防暴力破解：读取 / 扣减 / 快速校验 ----
    // 这些都在 UI 线程的“收集密码”阶段调用，不进 worker。

    static uint64_t NowUnix() { return (uint64_t)time(nullptr); }

    // 读取文件头中的保护状态；返回 false 表示不是有效的 v2 加密文件
    static bool ReadProtState(const std::wstring& path, FileProtState& out) {
        fe::FileState st;
        if (!fe::ReadProtState(path, st)) return false;
        out.isV2        = true;
        out.isProtected = st.isProtected;
        out.action      = (st.action == fe::EXHAUST_LOCK) ? ProtectionAction::Lock
                                                          : ProtectionAction::Delete;
        out.maxTries    = st.maxTries;
        out.remaining   = st.remaining;
        out.lockDays    = st.lockDays;
        out.lockUntil   = st.lockUntil;
        return true;
    }
    static bool WriteMutableState(const std::wstring& path, int remaining, uint64_t lockUntil) {
        return fe::WriteMutableState(path, remaining, lockUntil);
    }
    static ProtVerify VerifyPassword(const std::wstring& path, const std::string& password,
                                     FileProtState& out) {
        fe::FileState st;
        const fe::VerifyResult r = fe::VerifyPassword(path, password, st);
        if (r == fe::VerifyResult::Unavailable) return ProtVerify::Unavailable;
        out.isV2        = true;
        out.isProtected = st.isProtected;
        out.action      = (st.action == fe::EXHAUST_LOCK) ? ProtectionAction::Lock
                                                          : ProtectionAction::Delete;
        out.maxTries    = st.maxTries;
        out.remaining   = st.remaining;
        out.lockDays    = st.lockDays;
        out.lockUntil   = st.lockUntil;
        return (r == fe::VerifyResult::Ok) ? ProtVerify::Ok : ProtVerify::Wrong;
    }
    static int ConsumeAttempt(const std::wstring& path, const FileProtState& st,
                              std::wstring& outMsg) {
        fe::FileState fst;
        fst.isProtected = st.isProtected;
        fst.action      = (st.action == ProtectionAction::Lock) ? fe::EXHAUST_LOCK
                                                                : fe::EXHAUST_DELETE;
        fst.maxTries    = st.maxTries;
        fst.remaining   = st.remaining;
        fst.lockDays    = st.lockDays;
        fst.lockUntil   = st.lockUntil;
        std::string msg;
        const int r = fe::ConsumeAttempt(path, fst, msg);
        outMsg = utf8_to_wstring(msg);
        return r;
    }
    static void encryptFileTo(const std::wstring& input_path, const std::wstring& out_path,
                              const std::string& password, int iterations,
                              const Protection& prot,
                              const std::wstring& decoy_path = std::wstring(),
                              const std::string& decoy_password = std::string(),
                              bool single_slot = false) {
        fe::Protection fp;
        fp.enabled  = prot.enabled;
        fp.maxTries = prot.maxTries;
        fp.action   = (prot.action == ProtectionAction::Lock) ? fe::EXHAUST_LOCK
                                                              : fe::EXHAUST_DELETE;
        fp.lockDays = prot.lockDays;

        // 把共用实现上报的 (cur/total) 归一化成"本文件 = 1 个单位"。
        // 直接用它上报的字节数会在保留源文件（总量只算 1 倍）时提前冲到 100%。
        const uint64_t unit = FileSizeOfPath(input_path);
        const double u = (double)(unit ? unit : 1);
        bool started = false;
        fe::ProgressFn prog = [&](uint64_t cur, uint64_t total) {
            ThrowIfCancelled();
            if (!started) { ProgressBeginFile(unit ? unit : 1); started = true; }
            ProgressSetFile(total ? (uint64_t)((double)cur / (double)total * u) : 0);
        };
        fe::EncryptFileTo(input_path, out_path, password, iterations, fp,
                          decoy_path, decoy_password, prog, single_slot);
        if (!started) ProgressBeginFile(unit ? unit : 1);
        ProgressSetFile(unit ? unit : 1);
        ProgressEndFile();
    }
    static void decryptFileTo(const std::wstring& input_path, const std::wstring& out_path,
                              const std::string& password) {
        try {
            DecryptImpl(input_path, out_path, password);
        }
        catch (...) {
            // 密码错误 / 文件被篡改 / 中途失败：不要留下残破的输出文件
            DeleteFileW(out_path.c_str());
            throw;
        }
    }
};

void FileEncryptor::DecryptImpl(const std::wstring& input_path, const std::wstring& out_path,
                                const std::string& password) {
    // 同理归一化：.enc 里有两个槽，共用实现只解其中一个，
    // 直接用它的字节数会让进度停在约 50% 再跳。
    const uint64_t unit = FileSizeOfPath(input_path);
    const double u = (double)(unit ? unit : 1);
    bool started = false;
    fe::ProgressFn prog = [&](uint64_t cur, uint64_t total) {
        ThrowIfCancelled();
        if (!started) { ProgressBeginFile(unit ? unit : 1); started = true; }
        ProgressSetFile(total ? (uint64_t)((double)cur / (double)total * u) : 0);
    };
    fe::DecryptFileTo(input_path, out_path, password, prog);
    if (!started) ProgressBeginFile(unit ? unit : 1);
    ProgressSetFile(unit ? unit : 1);
    ProgressEndFile();
}
// 安全删除：passes 为覆写次数（0 = 直接删除）
static void SecureDeleteFile(const std::wstring& wPath, int passes,
                             const std::function<void(uint64_t)>& onProgress) {
    if (onProgress) {
        // 共用实现上报的是**累计**字节数，而 onProgress 的约定是“本次新增”。
        // 必须在这里转成增量 —— 否则调用方会把累计值当增量反复累加，
        // 进度呈平方级暴涨（10GB 覆写只写几十 MB 就冲到 100%）。
        uint64_t last = 0;
        fe::SecureDeleteFile(wPath, passes, [&onProgress, &last](uint64_t cur, uint64_t) {
            ThrowIfCancelled();
            if (cur > last) { onProgress(cur - last); last = cur; }
        });
    } else {
        fe::SecureDeleteFile(wPath, passes);
    }
}
std::wstring g_exe_dir;

std::wstring GetExeDirectoryW() {
    wchar_t buffer[MAX_PATH];
    GetModuleFileNameW(NULL, buffer, MAX_PATH);
    std::wstring exe_path(buffer);
    size_t pos = exe_path.find_last_of(L"\\/");
    if (pos != std::wstring::npos) {
        return exe_path.substr(0, pos + 1);
    }
    return L"";
}

// 打开文件：解密时只过滤 *.enc，加密时可选所有文件
std::wstring OpenFileDialog(bool forDecrypt) {
    OPENFILENAMEW ofn = { 0 };
    wchar_t szFile[1024] = { 0 };
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = GetActiveWindow();
    ofn.lpstrFile = szFile;
    ofn.nMaxFile = sizeof(szFile) / sizeof(wchar_t);
    // 过滤器是“显示名\0通配符\0显示名\0通配符\0\0”的双零结尾串
    static std::wstring filter;
    if (forDecrypt) {
        filter = tr(L"加密文件 (*.enc)", L"Encrypted files (*.enc)") + std::wstring(1, L'\0') + L"*.enc" +
                 std::wstring(1, L'\0') +
                 tr(L"所有文件 (*.*)", L"All files (*.*)") + std::wstring(1, L'\0') + L"*.*" +
                 std::wstring(2, L'\0');
    }
    else {
        filter = tr(L"所有文件 (*.*)", L"All files (*.*)") + std::wstring(1, L'\0') + L"*.*" +
                 std::wstring(2, L'\0');
    }
    ofn.lpstrFilter = filter.c_str();
    ofn.nFilterIndex = 1;
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_EXPLORER;
    if (GetOpenFileNameW(&ofn)) return std::wstring(szFile);
    return L"";
}

// “每次都询问”输出位置时使用
std::wstring SaveFileDialog(const std::wstring& suggestedName) {
    OPENFILENAMEW ofn = { 0 };
    wchar_t szFile[1024] = { 0 };
    wcsncpy_s(szFile, suggestedName.c_str(), _TRUNCATE);
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = GetActiveWindow();
    ofn.lpstrFile = szFile;
    ofn.nMaxFile = sizeof(szFile) / sizeof(wchar_t);
    ofn.lpstrFilter = L"*.*\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_OVERWRITEPROMPT | OFN_EXPLORER;
    if (GetSaveFileNameW(&ofn)) return std::wstring(szFile);
    return L"";
}

// 选择“指定目录”时使用
std::wstring PickFolderDialog(HWND owner, const std::wstring& initial) {
    std::wstring result;
    IFileDialog* dlg = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&dlg))) && dlg) {
        DWORD opts = 0;
        if (SUCCEEDED(dlg->GetOptions(&opts))) {
            dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        }
        if (!initial.empty()) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(SHCreateItemFromParsingName(initial.c_str(), NULL, IID_PPV_ARGS(&item))) && item) {
                dlg->SetFolder(item);
                item->Release();
            }
        }
        if (SUCCEEDED(dlg->Show(owner))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dlg->GetResult(&item)) && item) {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                    result = path;
                    CoTaskMemFree(path);
                }
                item->Release();
            }
        }
        dlg->Release();
    }
    return result;
}

static std::vector<std::wstring> PickFilesMulti(HWND owner);

// 选文件还是选文件夹。
// 系统的文件对话框只能二选一（FOS_PICKFOLDERS 与 FOS_FILEMUSTEXIST 互斥，
// 同时设置只会得到纯文件夹模式），没有"文件或文件夹都行"的开关。
// 实测"高亮文件夹再点确定"只会进入该文件夹、不会返回它（shell 行为），
// 所以对话框只负责选文件；Shift+点击 = 直接弹纯文件夹选择框。
static std::vector<std::wstring> PickFilesOrFolder(HWND owner, bool folderMode) {
    std::vector<std::wstring> out;
    if (folderMode) {
        const std::wstring dir = PickFolderDialog(owner, L"");
        if (!dir.empty()) out.push_back(dir);
        return out;
    }
    return PickFilesMulti(owner);
}

// 分裂按钮的「▾」菜单：选文件夹时置位，随后投递的 WM_COMMAND 会读到它。
static bool g_pickFolderRequested = false;

// 本次主操作要不要直接弹文件夹选择框（下拉菜单点了"选择文件夹"，或按住 Shift 点按钮）
static bool PickFolderModeRequested() {
    const bool folder = g_pickFolderRequested ||
                        ((GetKeyState(VK_SHIFT) & 0x8000) != 0);
    g_pickFolderRequested = false;
    return folder;
}

// 多选文件选择器。加密 / 解密 / 安全删除共用，所以按钮和拖放能走同一条批量流程。
static std::vector<std::wstring> PickFilesMulti(HWND owner) {
    std::vector<std::wstring> out;
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&dlg))) || !dlg) {
        return out;
    }
    DWORD opts = 0;
    if (SUCCEEDED(dlg->GetOptions(&opts))) {
        dlg->SetOptions(opts | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);
    }
    // 注：shell 不支持"文件和文件夹混选"。高亮文件夹再点确定只会进入该文件夹，
    // 所以这里只做选文件；选整个文件夹请按住 Shift 点主按钮（或直接把文件夹拖进来）。
    dlg->SetOkButtonLabel(g_langEnglish ? L"Select" : L"选择");
    dlg->SetTitle(g_langEnglish ? L"Select file(s) — hold Shift to pick a folder"
                                : L"选择文件（要选择整个文件夹：按住 Shift 点按钮，或直接拖进来）");

    if (SUCCEEDED(dlg->Show(owner))) {
        IShellItemArray* items = nullptr;
        dlg->GetResults(&items);
        DWORD n = 0;
        if (items) items->GetCount(&n);
        {
            for (DWORD i = 0; i < n; ++i) {
                IShellItem* it = nullptr;
                if (SUCCEEDED(items->GetItemAt(i, &it)) && it) {
                    PWSTR path = nullptr;
                    if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                        out.push_back(path);
                        CoTaskMemFree(path);
                    }
                    it->Release();
                }
            }
        }
        if (items) items->Release();
    }
    dlg->Release();
    return out;
}

static void ShowProgressBar(bool show) {
    if (g_mainWnd) {
        PostMessageW(g_mainWnd, WM_APP_SHOW_PROGRESS, show ? 1 : 0, 0);
    }
    else {
        g_progVisible = show;
    }
}

// 进度上报节流用的状态（工作线程私有）
static int       g_progLastPos  = -1;
static ULONGLONG g_progLastTick = 0;

// 按“所有文件的总字节数”折算整体进度（0.0 ~ 1.0），再投递给 UI 线程
static void SetProgressFraction(double overall) {
    int pos = (int)(overall * 100.0 + 0.5);
    if (pos < 0) pos = 0;
    if (pos > 100) pos = 100;

    // 节流。安全删除大文件时 fe::SecureDeleteFile 每 64KB 就回调一次，
    // 一秒能 post 上万条 WM_APP_UPDATE_PROGRESS，把 WM_PAINT 挤到队列最后 ——
    // 表现就是主界面三个按钮一个一个慢慢刷出来（隔 2-3 秒才出一个）。
    // 这里限制到最多约 30 次/秒，且百分比没变时最多 2 次/秒。
    const ULONGLONG now = GetTickCount64();
    if (pos == g_progLastPos) {
        if (now - g_progLastTick < 500) return;
    }
    else {
        if (now - g_progLastTick < 33) return;
    }
    g_progLastPos = pos;
    g_progLastTick = now;

    if (g_mainWnd) {
        PostMessageW(g_mainWnd, WM_APP_UPDATE_PROGRESS, (WPARAM)pos, 0);
    }
    else {
        g_progTarget = (double)pos;
    }
}

// ---- 进度生命周期（工作线程调用）----

static void ProgressReset(uint64_t totalBytes) {
    g_progTotalBytes = totalBytes ? totalBytes : 1;
    g_progDoneBytes = 0;
    g_progFileTotal = 0;
    g_progFileDone = 0;
}

static void ProgressBeginFile(uint64_t fileBytes) {
    g_progFileTotal = fileBytes;
    g_progFileDone = 0;
    SetProgressFraction((double)g_progDoneBytes.load() / (double)g_progTotalBytes.load());
}

static void ProgressAdd(uint64_t bytes) {
    g_progFileDone += bytes;
    const uint64_t overall = g_progDoneBytes.load() + g_progFileDone.load();
    SetProgressFraction((double)overall / (double)g_progTotalBytes.load());
}

// 直接设定"本文件已完成的工作量"。
// v3 会写两段密文（真实载荷 + 诱饵/随机填充），实际字节数约为文件的两倍，
// 所以不能拿共用实现上报的字节数直接当进度，必须按比例归一到文件大小，
// 才能和 ProgressReset 里 (文件大小 ×(1+覆写次数)) 的口径对齐。
static void ProgressSetFile(uint64_t doneBytes) {
    g_progFileDone = doneBytes;
    const uint64_t overall = g_progDoneBytes.load() + g_progFileDone.load();
    SetProgressFraction((double)overall / (double)g_progTotalBytes.load());
}

static void ProgressEndFile() {
    g_progDoneBytes += g_progFileTotal.load();
    g_progFileTotal = 0;
    g_progFileDone = 0;
    SetProgressFraction((double)g_progDoneBytes.load() / (double)g_progTotalBytes.load());
}

static void ProgressFinish() {
    SetProgressFraction(1.0);
    ShowProgressBar(false);
}

// 递归收集目录（含子目录）。删完文件后要按"先子后父"的顺序移除，
// 所以这里把整棵目录树都记下来，而不是只记请求里给的那个根。
static void CollectDirsRecursive(const std::wstring& path, std::vector<std::wstring>& out) {
    out.push_back(path);
    WIN32_FIND_DATAW fd;
    const std::wstring search = path + L"\\*";
    HANDLE h = FindFirstFileW(search.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            CollectDirsRecursive(path + L"\\" + fd.cFileName, out);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// 递归收集文件
static void CollectFilesRecursive(const std::wstring& path, std::vector<std::wstring>& out) {
    WIN32_FIND_DATAW fd;
    std::wstring search = path + L"\\*";
    HANDLE h = FindFirstFileW(search.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        std::wstring full = path + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            CollectFilesRecursive(full, out);
        }
        else {
            out.push_back(full);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// ---------- 窗口布局 ----------
// 主窗口尺寸是固定的（不可拉伸），但会在“空闲”和“工作中”两种高度之间切换：
// 空闲时紧凑，工作时才为进度条与取消按钮让出空间，避免下方留一大片空白。
#define ANIM_TIMER_ID 1
#define TASK_TIMER_ID 4   // 任务清单刷新（估算剩余时间）；不能与 TIMER_BG_EXIT(2) 撞号
#define ANIM_FRAME_MS 15

static bool      g_animRunning = false;
static ULONGLONG g_animLastTick = 0;
static float     g_btnHover[8] = {};          // 下标 = 控件 ID，0..1 悬停渐变
static int       g_winHFrom = 0, g_winHTo = 0;
static float     g_winHT = 1.0f;              // 高度过渡进度 0..1

static void StartAnimation();

// 主界面按钮的子类化过程：按钮自己跟踪鼠标进入/离开。
// 之前靠父窗口的 WM_MOUSEMOVE 判断，但鼠标落在子控件上时父窗口收不到该消息，
// 导致主界面按钮实际上从来没有悬停高亮。
// ==================== 「安全删除」按钮的 OLE 拖放目标 ====================
//
// 为什么要用 IDropTarget 而不是 WM_DROPFILES：
// 需求是「文件拖到按钮**上方**时按钮就高亮、文字变成松开删除」。
// DragAcceptFiles/WM_DROPFILES 只在**松手那一刻**才给一次消息，
// 拿不到「拖拽经过」的时机；OLE 的 DragEnter/DragOver/DragLeave 才可以。

// 切换按钮的「拖拽悬停」外观
static void SetDropOnDelete(bool on) {
    if (g_dropOnDelete == on) return;
    g_dropOnDelete = on;
    if (g_hBtn3) {
        SetWindowTextW(g_hBtn3, on ? tr(L"松开删除", L"Release to delete").c_str()
                                   : tr(L"安全删除", L"Secure delete").c_str());
        InvalidateRect(g_hBtn3, NULL, FALSE);
    }
}

// 数据对象里是否有文件（CF_HDROP）
static bool DropHasFiles(IDataObject* data) {
    if (!data) return false;
    FORMATETC fmt = { CF_HDROP, NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    return data->QueryGetData(&fmt) == S_OK;
}

// 取出拖进来的文件（目录会递归展开）
static bool DropExtractFiles(IDataObject* data, std::vector<std::wstring>& out) {
    if (!data) return false;
    FORMATETC fmt = { CF_HDROP, NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    STGMEDIUM med = {};
    if (data->GetData(&fmt, &med) != S_OK) return false;

    bool ok = false;
    HDROP hDrop = (HDROP)GlobalLock(med.hGlobal);
    if (hDrop) {
        const UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, NULL, 0);
        for (UINT i = 0; i < count; ++i) {
            wchar_t buf[MAX_PATH * 4];
            if (DragQueryFileW(hDrop, i, buf, _countof(buf))) {
                std::wstring p(buf);
                // 原样保留路径：文件夹不能在这里展开成文件列表，
                // 否则安全删除拿不到"要一并移除的目录"，删完文件会留下空文件夹。
                // 需要展开的地方（加密/解密）自己再递归。
                out.push_back(p);
            }
        }
        GlobalUnlock(med.hGlobal);
        ok = true;
    }
    ReleaseStgMedium(&med);
    return ok;
}

class DeleteDropTarget : public IDropTarget {
public:
    explicit DeleteDropTarget(HWND owner) : owner_(owner) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDropTarget) {
            *ppv = static_cast<IDropTarget*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return (ULONG)InterlockedIncrement(&ref_);
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = (ULONG)InterlockedDecrement(&ref_);
        if (n == 0) delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* data, DWORD, POINTL, DWORD* effect) override {
        hasFiles_ = DropHasFiles(data);
        SetDropOnDelete(hasFiles_);
        if (effect) *effect = hasFiles_ ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL, DWORD* effect) override {
        // 之前这里无条件返回 COPY：即使拖的是文字/网页链接，光标也显示可放下，
        // 而 DragEnter 已经判定 NONE。保持一致才能让用户看懂“能不能松手”。
        if (effect) *effect = hasFiles_ ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragLeave() override {
        hasFiles_ = false;
        SetDropOnDelete(false);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Drop(IDataObject* data, DWORD, POINTL, DWORD* effect) override {
        hasFiles_ = false;
        SetDropOnDelete(false);
        if (effect) *effect = DROPEFFECT_COPY;

        std::vector<std::wstring> files;
        if (!DropExtractFiles(data, files) || files.empty()) return S_OK;

        // 先把待删清单存好，再通知主线程 —— 顺序反了确认框会读到空列表
        {
            std::lock_guard<std::mutex> lk(g_dropMutex);
            g_droppedForDelete = std::move(files);
        }
        if (owner_) PostMessageW(owner_, WM_APP_SECURE_DELETE_DROP, 0, 0);
        return S_OK;
    }

private:
    LONG ref_ = 1;
    HWND owner_ = nullptr;
    bool hasFiles_ = false;   // 本次拖拽是否真的带了文件（决定 DragOver 的鼠标效果）
};

// 全局持有：Release 时自删，这里存裸指针即可
static DeleteDropTarget* g_deleteDropTarget = nullptr;

static void RegisterDeleteDropTarget(HWND owner, HWND btn) {
    if (!btn) return;
    OleInitialize(NULL);   // 幂等；已初始化会返回 S_FALSE
    g_deleteDropTarget = new DeleteDropTarget(owner);
    if (RegisterDragDrop(btn, g_deleteDropTarget) != S_OK) {
        g_deleteDropTarget->Release();
        g_deleteDropTarget = nullptr;
    }
}

// 键盘焦点在四个自绘按钮之间循环（定义见「键盘可达」一节）
static void MoveMainFocus(int fromId, bool backwards);

// 焦点环只在"用键盘操作"时显示：鼠标点过按钮之后就隐藏。
// 这是 Windows 自己的按键提示（UISF_HIDEFOCUS）惯例——鼠标用户不需要看到焦点框。
bool g_showFocusRing = false;

static void SetFocusRingFromKeyboard(bool fromKeyboard) {
    if (g_showFocusRing == fromKeyboard) return;
    g_showFocusRing = fromKeyboard;
    if (g_hBtn1) InvalidateRect(g_hBtn1, NULL, FALSE);
    if (g_hBtn2) InvalidateRect(g_hBtn2, NULL, FALSE);
    if (g_hBtn3) InvalidateRect(g_hBtn3, NULL, FALSE);
}

// 分裂按钮右侧「▾」区域的宽度（96dpi 设计值）：点这里是选文件夹
static const int kMainBtnChev = 24;

static LRESULT CALLBACK MainBtnSubclassProc(HWND h, UINT msg, WPARAM wParam, LPARAM lParam,
                                            UINT_PTR id, DWORD_PTR) {
    const int ctl = (int)id;
    switch (msg) {
    case WM_MOUSEMOVE:
        // 鼠标移到按钮上时把文件名的 tooltip 收起来，避免它悬在原地不消失
        HideFileNameTooltip();
        if (ctl >= 0 && ctl < 8 && !g_hoverBtn[ctl]) {
            g_hoverBtn[ctl] = true;
            StartAnimation();
        }
        {
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, h, 0 };
            TrackMouseEvent(&tme);
        }
        break;
    case WM_MOUSELEAVE:
        if (ctl >= 0 && ctl < 8 && g_hoverBtn[ctl]) {
            g_hoverBtn[ctl] = false;
            StartAnimation();
        }
        break;
    case WM_LBUTTONDOWN: {
        SetFocusRingFromKeyboard(false);   // 鼠标操作：不再显示焦点环
        // 三个主操作按钮：右端 ▾ 区点开"选文件/选文件夹"菜单
        if (ctl >= 1 && ctl <= 3) {
            RECT crc;
            GetClientRect(h, &crc);
            const int x = (int)(short)LOWORD(lParam);
            if (x >= crc.right - UiPx(kMainBtnChev)) {
                POINT pt;
                GetCursorPos(&pt);
                HMENU menu = CreatePopupMenu();
                const std::wstring pickFile = tr(L"选择文件…", L"Select files…");
                const std::wstring pickDir  = tr(L"选择文件夹…", L"Select folder…");
                AppendMenuW(menu, MF_STRING, 1, pickFile.c_str());
                AppendMenuW(menu, MF_STRING, 2, pickDir.c_str());
                SetForegroundWindow(h);
                const int cmd = TrackPopupMenu(menu,
                                               TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN,
                                               pt.x, pt.y, 0, h, nullptr);
                DestroyMenu(menu);
                PostMessageW(h, WM_NULL, 0, 0);   // 菜单收起的常规善后
                if (cmd == 1 || cmd == 2) {
                    g_pickFolderRequested = (cmd == 2);
                    PostMessageW(GetParent(h), WM_COMMAND, MAKEWPARAM(ctl, 0), 0);
                }
                return 0;
            }
        }
        break;
    }
    case WM_MOUSEWHEEL:
        // 滚轮会先发给"有焦点的子控件"（按钮），这里转发给主窗口去翻任务清单
        SendMessageW(GetParent(h), WM_MOUSEWHEEL, wParam, lParam);
        return 0;
    case WM_KEYDOWN:
        SetFocusRingFromKeyboard(true);   // 键盘操作：显示焦点环
        // 主窗口不是对话框，没有对话框管理器帮忙分发 Tab，这里自己处理：
        // Tab / Shift+Tab 循环焦点，Enter 触发当前按钮（空格由 BUTTON 控件自己处理）。
        if (wParam == VK_TAB) {
            MoveMainFocus(ctl, (GetKeyState(VK_SHIFT) & 0x8000) != 0);
            return 0;
        }
        if (wParam == VK_RETURN) {
            SendMessageW(h, BM_CLICK, 0, 0);
            return 0;
        }
        break;
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
        // 焦点变化要重绘才能画出/擦掉焦点环
        InvalidateRect(h, NULL, FALSE);
        break;
    default:
        break;
    }
    return DefSubclassProc(h, msg, wParam, lParam);
}

// 主按钮宽度：按当前语言文字实测，只留较小的内边距，让主界面更紧凑。
// 关键：测量用的字重/抗锯齿必须与真正绘制时完全一致，否则算出来的宽度会偏小。
static int MainButtonWidth() {
    HDC dc = GetDC(NULL);
    if (!dc) return UiPx(112);

    auto measure = [&](const std::wstring& s, bool semibold) {
        HFONT font = UiFont(UiPx(15), semibold, true);
        HGDIOBJ old = font ? SelectObject(dc, font) : nullptr;
        RECT r = { 0, 0, 0, 0 };
        DrawTextW(dc, s.c_str(), (int)s.size(), &r, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
        if (old) SelectObject(dc, old);
        return r.right - r.left;
    };
    int textW = measure(tr(L"加密文件", L"Encrypt file"), false);
    const int w2 = measure(tr(L"解密文件", L"Decrypt file"), false);
    if (w2 > textW) textW = w2;
    // 安全删除按钮的文案更长（"松开删除" 也要放得下），一并计入
    const int w3 = measure(tr(L"安全删除", L"Secure delete"), false);
    if (w3 > textW) textW = w3;
    const int w3b = measure(tr(L"松开删除", L"Release to delete"), false);
    if (w3b > textW) textW = w3b;

    ReleaseDC(NULL, dc);

    const int bw = textW + UiPx(52) + UiPx(kMainBtnChev);   // 左右内边距 + 右侧 ▾ 区
    return bw > UiPx(108) ? bw : UiPx(108);
}

// 主窗口网格：边距/间距统一取 4 的倍数（4/8/12/16/24）。
// 三个主按钮组、进度条三行、右上角设置按钮都以 kMainSideMargin 为左右基准，
// 这样它们的边缘能对齐在同一列竖线上。
// 窗口宽度固定 = 按钮组宽 + 两侧留白（窗口不可拉伸，见 WinMain 的窗口样式）。
static const int kMainSideMargin = 24;   // 96dpi 设计值：窗口左右留白
static const int kMainBtnGap     = 16;   // 三个主按钮之间的水平间距
static const int kMainBtnH       = 44;   // 主按钮高度
static const int kMainRowHeight  = 18;   // 进度区每行（文件名/进度条/信息）高度
static const int kMainRowGap     = 8;    // 进度区行间距
static const int kMainTopMargin  = 12;   // 设置按钮上边距
static const int kMainSettingW   = 40;   // 设置按钮宽
static const int kMainSettingH   = 28;   // 设置按钮高
// 主按钮在设置按钮下方另起一行：12 + 28 + 8 = 48
static const int kMainBtnY       = kMainTopMargin + kMainSettingH + 8;

static int MainClientWidth() {
    // 三个按钮并排 + 两个间距 + 左右留白
    return MainButtonWidth() * 3 + UiPx(kMainBtnGap) * 2 + UiPx(2 * kMainSideMargin);
}

// 进度区顶边：主按钮下方 16px
static int ProgressRectTop() { return UiPx(kMainBtnY) + UiPx(kMainBtnH) + UiPx(16); }

// 三行：文件名（进度条上方）、进度条、信息行（下方）。
// WM_PAINT 与布局共用；左右内边距与按钮组一致，避免进度条比按钮组宽出一截。
static void ProgressRects(const RECT& rc, RECT& file, RECT& bar, RECT& info) {
    const int pad = UiPx(kMainSideMargin);
    const int top = ProgressRectTop();
    file = { pad, top, rc.right - pad, top + UiPx(kMainRowHeight) };
    bar  = { pad, file.bottom + UiPx(kMainRowGap), rc.right - pad,
             file.bottom + UiPx(kMainRowGap) + UiPx(kMainRowHeight) };
    info = { pad, bar.bottom + UiPx(kMainRowGap), rc.right - pad,
             bar.bottom + UiPx(kMainRowGap) + UiPx(kMainRowHeight) };
}

// ---------- 批量任务清单（进度区下方，右下角小三角展开） ----------
static const int kTaskRowH    = 26;   // 设计像素：每行高度
static const int kTaskFooterH = 22;   // 右下角小三角所在的那条
static const int kTaskMaxRows = 5;    // 展开后最多直接列出几条（其余折成一行）

// 清单里的一行 = 一个文件（用户要的是"每个文件都能单独看到/跳过"）
struct TaskRowItem {
    uint64_t     taskId;
    int          fileIndex;
    TaskKind     kind;
    std::wstring label;     // 文件名
    uint64_t     bytes;
    int          passes = 1; // 覆写趟数，用于把"该文件进度"折算成整文件百分比
    bool         running;   // 正在处理的那一个
};

// 快照：运行中任务里"尚未处理完"的文件 + 排队任务的全部文件
static void SnapshotRows(std::vector<TaskRowItem>& out) {
    out.clear();
    std::lock_guard<std::mutex> lk(g_queueMutex);
    const int cur = g_runningFileIndex.load();
    if (g_runningMetaValid) {
        // 先放"正在写的这一个"，再按剩余顺序放后面的
        const int n = (int)g_runningMeta.files.size();
        auto pushRow = [&](int i, bool running) {
            if (i < 0 || i >= n) return;
            TaskRowItem it;
            it.taskId    = g_runningMeta.id;
            it.fileIndex = i;
            it.kind      = g_runningMeta.kind;
            it.label     = FileNameOf(g_runningMeta.files[(size_t)i]);
            it.bytes     = (size_t)i < g_runningMeta.fileBytes.size()
                               ? g_runningMeta.fileBytes[(size_t)i] : 0;
            it.passes    = g_runningMeta.passes > 0 ? g_runningMeta.passes : 1;
            it.running   = running;
            out.push_back(std::move(it));
        };
        if (cur >= 0) pushRow(cur, true);
        {
            std::lock_guard<std::mutex> lk2(g_orderMutex);
            for (int idx : g_runOrder) pushRow(idx, false);
        }
    }
    for (const auto& t : g_taskQueue) {
        for (size_t i = 0; i < t.meta.files.size(); ++i) {
            TaskRowItem it;
            it.taskId    = t.meta.id;
            it.fileIndex = (int)i;
            it.kind      = t.meta.kind;
            it.label     = FileNameOf(t.meta.files[i]);
            it.bytes     = i < t.meta.fileBytes.size() ? t.meta.fileBytes[i] : 0;
            it.passes    = t.meta.passes > 0 ? t.meta.passes : 1;
            it.running   = false;
            out.push_back(std::move(it));
        }
    }
}

// ---- 运行中批次的剩余顺序操作 ----
static void SkipRowInRunning(int fileIndex) {
    std::lock_guard<std::mutex> lk(g_orderMutex);
    for (size_t i = 0; i < g_runOrder.size(); ++i) {
        if (g_runOrder[i] == fileIndex) { g_runOrder.erase(g_runOrder.begin() + i); return; }
    }
}

// 把 rowA 位置的文件挪到 rowB 之前（两者都是运行中批次里的待处理行）
static void MoveRowInRunning(int fromFileIndex, int toFileIndex) {
    std::lock_guard<std::mutex> lk(g_orderMutex);
    int fi = -1, ti = -1;
    for (size_t i = 0; i < g_runOrder.size(); ++i) {
        if (g_runOrder[i] == fromFileIndex) fi = (int)i;
        if (g_runOrder[i] == toFileIndex)   ti = (int)i;
    }
    if (fi < 0 || ti < 0 || fi == ti) return;
    const int v = g_runOrder[(size_t)fi];
    g_runOrder.erase(g_runOrder.begin() + fi);
    if (fi < ti) --ti;
    if (ti < 0) ti = 0;
    if (ti > (int)g_runOrder.size()) ti = (int)g_runOrder.size();
    g_runOrder.insert(g_runOrder.begin() + ti, v);
}

// 清单额外占用的高度（0 = 没有任务，完全不占位）
// 可见行数：清单展开时最多 kTaskMaxRows 行，超出用滚轮翻
static int VisibleTaskRows() {
    std::vector<TaskRowItem> v;
    SnapshotRows(v);
    if (v.empty() || !g_taskListExpanded) return 0;
    return (int)v.size() > kTaskMaxRows ? kTaskMaxRows : (int)v.size();
}

static int TaskPanelExtraHeight() {
    std::vector<TaskRowItem> v;
    SnapshotRows(v);
    if (v.empty()) return 0;
    // 少于一屏时高度正好等于内容，不留空档
    return UiPx(kTaskFooterH) + VisibleTaskRows() * UiPx(kTaskRowH);
}

// 右下角小三角
static RECT TaskToggleRect(const RECT& rc) {
    const int size = UiPx(20);
    const int bottom = rc.bottom - UiPx(0);
    const int left = rc.right - UiPx(kMainSideMargin) - size;
    return RECT{ left, bottom - size - UiPx(1), left + size, bottom - UiPx(1) };
}

// 每一行的矩形（只在展开时有效）。调用方必须传入同一份快照，
// 否则"取行矩形"和"取任务列表"之间队列变化会导致下标越界。
// rows[i] 对应"清单里的第 g_taskScroll + i 条"；调用方用 TaskRowIndex(i) 换算
static void TaskRowRects(const RECT& rc, const std::vector<TaskRowItem>& v,
                         std::vector<RECT>& rows, RECT& /*overflow*/) {
    rows.clear();
    if (!g_taskListExpanded || v.empty()) return;
    const int pad   = UiPx(kMainSideMargin);
    const int rowH  = UiPx(kTaskRowH);
    const int shown = (int)v.size() > kTaskMaxRows ? kTaskMaxRows : (int)v.size();
    // 行紧贴底部 footer（小三角那一行）的上沿，不留空档
    int y = rc.bottom - UiPx(kTaskFooterH) - shown * rowH;
    for (int i = 0; i < shown; ++i) {
        rows.push_back(RECT{ pad, y, rc.right - pad, y + rowH });
        y += rowH;
    }
}

static int TaskRowIndex(int visibleIndex) { return g_taskScroll + visibleIndex; }

static void ClampTaskScroll() {
    std::vector<TaskRowItem> vv;
    SnapshotRows(vv);
    const int n = (int)vv.size();
    const int shown = n > kTaskMaxRows ? kTaskMaxRows : n;
    const int maxScroll = n - shown;
    if (maxScroll <= 0) g_taskScroll = 0;
    else if (g_taskScroll > maxScroll) g_taskScroll = maxScroll;
    if (g_taskScroll < 0) g_taskScroll = 0;
}

// 行尾的「放弃」小按钮
static RECT TaskCancelRect(const RECT& row) {
    const int s = UiPx(18);
    return RECT{ row.right - s - UiPx(4), row.top + (row.bottom - row.top - s) / 2,
                 row.right - UiPx(4), row.top + (row.bottom - row.top - s) / 2 + s };
}

// 从队列里摘掉某个任务的第 fileIndex 个文件（密码/保护策略是按文件下标对齐的，
// 必须三张表一起删，否则后面的文件会拿到前一个文件的密码）
static bool EraseFileFromTask(TaskRequest& t, int fileIndex) {
    if (fileIndex < 0 || fileIndex >= (int)t.files.size()) return false;
    t.files.erase(t.files.begin() + fileIndex);
    if (fileIndex < (int)t.perFilePasswords.size())
        t.perFilePasswords.erase(t.perFilePasswords.begin() + fileIndex);
    if (fileIndex < (int)t.perFileProts.size())
        t.perFileProts.erase(t.perFileProts.begin() + fileIndex);
    if (fileIndex < (int)t.meta.files.size()) t.meta.files.erase(t.meta.files.begin() + fileIndex);
    if (fileIndex < (int)t.meta.fileBytes.size())
        t.meta.fileBytes.erase(t.meta.fileBytes.begin() + fileIndex);
    t.meta.fileCount = (int)t.files.size();
    return true;
}

// 在同一个任务内把第 from 个文件挪到第 to 个位置（密码/保护策略跟着一起挪）
static void MoveFileInTask(TaskRequest& t, int from, int to) {
    const int n = (int)t.files.size();
    if (from < 0 || to < 0 || from >= n || to >= n || from == to) return;
    auto moveOne = [&](auto& vec) {
        if (from < (int)vec.size() && to <= (int)vec.size()) {
            auto v = std::move(vec[from]);
            vec.erase(vec.begin() + from);
            vec.insert(vec.begin() + to, std::move(v));
        }
    };
    moveOne(t.files);
    moveOne(t.perFilePasswords);
    moveOne(t.perFileProts);
    moveOne(t.meta.files);
    moveOne(t.meta.fileBytes);
}

// 点第 uiIndex 行的 ✕：只跳过这一个文件，剩下的继续处理
static void CancelRowAt(int uiIndex) {
    std::vector<TaskRowItem> rows;
    SnapshotRows(rows);
    if (uiIndex < 0 || uiIndex >= (int)rows.size()) return;
    const TaskRowItem it = rows[(size_t)uiIndex];

    if (g_runningMetaValid && g_runningMeta.id == it.taskId) {
        if (it.fileIndex == g_runningFileIndex.load()) {
            g_cancelCurrent = 1;   // 正在写：中断它（半成品随后被删掉），然后继续后面的
        }
        else {
            SkipRowInRunning(it.fileIndex);   // 还没轮到：直接从顺序表里摘掉
            if (g_mainWnd) PostMessageW(g_mainWnd, WM_APP_QUEUE_CHANGED, 0, 0);
        }
        return;
    }

    std::lock_guard<std::mutex> lk(g_queueMutex);
    for (auto& t : g_taskQueue) {
        if (t.meta.id == it.taskId) { EraseFileFromTask(t, it.fileIndex); return; }
    }
}

// 拖动排序：同一批里还没开始的文件之间互换位置
static void MoveRow(int from, int to) {
    std::vector<TaskRowItem> rows;
    SnapshotRows(rows);
    if (from < 0 || to < 0 || from >= (int)rows.size() || to >= (int)rows.size()) return;
    const TaskRowItem a = rows[(size_t)from];
    const TaskRowItem b = rows[(size_t)to];
    if (a.running || b.running) return;           // 正在写的那一个不动

    // 同一批「正在运行」的剩余文件：改顺序表即可
    if (g_runningMetaValid && a.taskId == b.taskId && g_runningMeta.id == a.taskId) {
        MoveRowInRunning(a.fileIndex, b.fileIndex);
        if (g_mainWnd) PostMessageW(g_mainWnd, WM_APP_QUEUE_CHANGED, 0, 0);
        return;
    }
    if (a.taskId != b.taskId) return;             // 只动同一批里排队的

    std::lock_guard<std::mutex> lk(g_queueMutex);
    for (auto& t : g_taskQueue) {
        if (t.meta.id == a.taskId) { MoveFileInTask(t, a.fileIndex, b.fileIndex); return; }
    }
}

// 估算用吞吐量（平滑后的字节/秒）
static double   g_taskBps = 0.0;
static uint64_t g_taskBpsLastBytes = 0;
static DWORD    g_taskBpsLastTick = 0;
static void UpdateTaskThroughput() {
    const DWORD now = GetTickCount();
    const uint64_t cur = g_progDoneBytes.load() + g_progFileDone.load();
    if (g_taskBpsLastTick == 0) { g_taskBpsLastTick = now; g_taskBpsLastBytes = cur; return; }
    const DWORD dt = now - g_taskBpsLastTick;
    if (dt < 250) return;
    const double inst = (double)(cur - g_taskBpsLastBytes) * 1000.0 / (double)dt;
    g_taskBps = (g_taskBps > 1.0) ? (g_taskBps * 0.7 + inst * 0.3) : inst;
    if (g_taskBps < 1.0) g_taskBps = 0.0;
    g_taskBpsLastTick = now;
    g_taskBpsLastBytes = cur;
}

// 高度由 ProgressRects 反推：之前 MainClientHeight 自己把 18/6/16 抄了一遍，
// 改进度区布局时很容易只改一处、导致底部多出或少掉一条空白。
static int MainClientHeight(bool busy) {
    const int extra = TaskPanelExtraHeight();
    if (!busy) return UiPx(kMainBtnY) + UiPx(kMainBtnH) + UiPx(kMainSideMargin) + extra;
    RECT rc = { 0, 0, 0, 0 };
    RECT file = {}, bar = {}, info = {};
    ProgressRects(rc, file, bar, info);
    return info.bottom + UiPx(kMainSideMargin) + extra;
}

// 摆放子控件；位置尺寸都没变时直接跳过 SetWindowPos。
// 窗口高度动画期间每帧都会收到 WM_SIZE，若每次都无条件重摆一次，
// 四颗按钮会跟着白重绘十几帧（动画本来就慢，越卡越明显）。
static void PlaceChild(HWND parent, HWND child, int x, int y, int w, int h) {
    if (!child) return;
    POINT pt = { x, y };
    ClientToScreen(parent, &pt);
    RECT cur = {};
    if (GetWindowRect(child, &cur) &&
        cur.left == pt.x && cur.top == pt.y &&
        cur.right - cur.left == w && cur.bottom - cur.top == h) {
        return;
    }
    SetWindowPos(child, NULL, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
}

// 把三个主按钮与右上角设置按钮摆到当前客户区宽度对应的位置。
// WM_CREATE 与 WM_SIZE 共用：创建时就用按 DPI 缩放后的坐标，否则会先用
// 未缩放的占位坐标摆一遍再被 WM_SIZE 纠正（120/144 DPI 下能看到位置跳动）。
static void LayoutMainControls(HWND hWnd) {
    if (!hWnd) return;
    RECT rc;
    GetClientRect(hWnd, &rc);

    const int btnW = MainButtonWidth();
    const int btnH = UiPx(kMainBtnH);
    const int gap = UiPx(kMainBtnGap);
    const int btnY = UiPx(kMainBtnY);
    int btnX = (rc.right - (btnW * 3 + gap * 2)) / 2;
    if (btnX < UiPx(kMainTopMargin)) btnX = UiPx(kMainTopMargin);

    PlaceChild(hWnd, g_hBtn1, btnX, btnY, btnW, btnH);
    PlaceChild(hWnd, g_hBtn2, btnX + btnW + gap, btnY, btnW, btnH);
    PlaceChild(hWnd, g_hBtn3, btnX + (btnW + gap) * 2, btnY, btnW, btnH);
    PlaceChild(hWnd, g_hLangBtn,
               rc.right - UiPx(kMainTopMargin) - UiPx(kMainSettingW), UiPx(kMainTopMargin),
               UiPx(kMainSettingW), UiPx(kMainSettingH));
}

// 主题/字体切换后让所有自绘控件整体重绘。
// 之前这里漏了 g_hBtn3：切主题后「安全删除」按钮会残留旧配色，直到鼠标扫过才更新。
static void InvalidateMainControls() {
    if (!g_mainWnd) return;
    InvalidateRect(g_mainWnd, NULL, FALSE);
    HWND buttons[] = { g_hBtn1, g_hBtn2, g_hBtn3, g_hLangBtn };
    for (HWND h : buttons) {
        if (h) InvalidateRect(h, NULL, FALSE);
    }
}

// ---------- 键盘可达 ----------
// 主窗口不是对话框，没有对话框管理器来分发 Tab，所以这里手工在四个按钮之间
// 移动焦点；Enter 直接触发当前按钮（空格由 BUTTON 控件自己处理）。
static const int kMainBtnOrder[] = { 1, 2, 3, 5 };

static HWND MainButtonById(int id) {
    switch (id) {
    case 1: return g_hBtn1;
    case 2: return g_hBtn2;
    case 3: return g_hBtn3;
    case 5: return g_hLangBtn;
    default: return NULL;
    }
}

static void MoveMainFocus(int fromId, bool backwards) {
    const int n = (int)(sizeof(kMainBtnOrder) / sizeof(kMainBtnOrder[0]));
    int idx = 0;
    for (int i = 0; i < n; ++i) {
        if (kMainBtnOrder[i] == fromId) { idx = i; break; }
    }
    const int next = backwards ? (idx + n - 1) % n : (idx + 1) % n;
    if (HWND target = MainButtonById(kMainBtnOrder[next])) SetFocus(target);
}

// ---------- 长文件名 tooltip ----------
// 进度条上方只放文件名（含路径会显示不全，超长时省略号截断）。
// 悬停时用 tooltip 显示完整路径，避免同名文件分不清正在处理哪一个。
static void HideFileNameTooltip() {
    if (!g_tipActive) return;
    g_tipActive = false;
    if (g_tipWnd) SendMessageW(g_tipWnd, TTM_TRACKACTIVATE, FALSE, 0);
}

static void UpdateFileNameTooltip(HWND hWnd, int x, int y) {
    if (!g_tipWnd || !g_progVisible || g_progFilePath.empty()) {
        HideFileNameTooltip();
        return;
    }

    RECT rc, fileRc = {}, bar = {}, info = {};
    GetClientRect(hWnd, &rc);
    ProgressRects(rc, fileRc, bar, info);
    POINT pt = { x, y };
    if (!PtInRect(&fileRc, pt)) {
        HideFileNameTooltip();
        return;
    }

    g_tipText = g_progFilePath;
    TOOLINFOW ti = {};
    ti.cbSize = sizeof(ti);
    ti.uFlags = TTF_TRACK | TTF_ABSOLUTE;
    ti.hwnd = hWnd;
    ti.uId = 1;
    ti.lpszText = g_tipText.data();
    SendMessageW(g_tipWnd, TTM_UPDATETIPTEXTW, 0, (LPARAM)&ti);

    POINT sp = pt;
    ClientToScreen(hWnd, &sp);
    sp.x += UiPx(12);
    sp.y += UiPx(20);   // 放在鼠标下方，避免盖住正在看的文件名
    SendMessageW(g_tipWnd, TTM_TRACKPOSITION, 0, MAKELPARAM(sp.x, sp.y));
    if (!g_tipActive) {
        g_tipActive = true;
        SendMessageW(g_tipWnd, TTM_TRACKACTIVATE, TRUE, (LPARAM)&ti);
    }
}

// 进度条填充色：浅色主题用 Windows 那种较深的绿，深色主题用亮一点的绿
static COLORREF ProgressGreen() {
    return UiIsDark() ? RGB(0x6C, 0xCB, 0x5E) : RGB(0x10, 0x7C, 0x10);
}

// 剩余时间文案
static std::wstring FormatEta(double seconds) {
    if (seconds < 1.0) return tr(L"不到 1 秒", L"<1s");
    const int s = (int)(seconds + 0.5);
    if (s < 60) return std::to_wstring(s) + tr(L" 秒", L"s");
    const int m = s / 60;
    const int r = s % 60;
    if (m < 60) return std::to_wstring(m) + tr(L" 分 ", L"m ") + std::to_wstring(r) + tr(L" 秒", L"s");
    return std::to_wstring(m / 60) + tr(L" 小时 ", L"h ") + std::to_wstring(m % 60) + tr(L" 分", L"m");
}

static void SetBusyLayout(bool busy) {
    if (!g_mainWnd) return;
    RECT rc;
    GetClientRect(g_mainWnd, &rc);
    const int target = MainClientHeight(busy);
    const int current = rc.bottom - rc.top;
    if (current == target && g_winHT >= 1.0f) return;

    // 在两种高度之间做 ease-out 过渡，而不是硬跳
    g_winHFrom = current;
    g_winHTo = target;
    g_winHT = (current == target) ? 1.0f : 0.0f;
    if (g_winHT < 1.0f) StartAnimation();
}

// 语言切换会改变按钮文字宽度，这里同步收紧窗口宽度
static void ApplyMainWindowWidth() {
    if (!g_mainWnd) return;
    RECT rc;
    GetClientRect(g_mainWnd, &rc);
    const int wantW = MainClientWidth();
    if (rc.right == wantW) return;

    RECT r = { 0, 0, wantW, rc.bottom };
    const DWORD style = (DWORD)GetWindowLongPtrW(g_mainWnd, GWL_STYLE);
    const DWORD exStyle = (DWORD)GetWindowLongPtrW(g_mainWnd, GWL_EXSTYLE);
    AdjustWindowRectEx(&r, style, FALSE, exStyle);
    SetWindowPos(g_mainWnd, NULL, 0, 0, r.right - r.left, r.bottom - r.top,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

// ---------- 动画 ----------
// 一个 15ms 的定时器同时驱动三类过渡：按钮悬停、窗口高度、进度条数值。
// 没有动画在进行时定时器会被关掉，不产生额外开销。
// 时长集中在这里定义，保证同一界面里的过渡节奏一致（悬停 120ms、高度 180ms、
// 进度 150ms），缓动统一走 UiEaseOutCubic。
static const float kHoverSeconds    = 0.12f;
static const float kWindowSeconds   = 0.18f;
static const float kProgressSeconds = 0.15f;

static void StartAnimation() {
    if (!g_mainWnd || g_animRunning) return;
    g_animRunning = true;
    g_animLastTick = 0;
    SetTimer(g_mainWnd, ANIM_TIMER_ID, ANIM_FRAME_MS, NULL);
}

static void ApplyClientHeight(int clientH) {
    if (!g_mainWnd || clientH <= 0) return;
    RECT rc;
    GetClientRect(g_mainWnd, &rc);
    RECT r = { 0, 0, rc.right, clientH };
    const DWORD style = (DWORD)GetWindowLongPtrW(g_mainWnd, GWL_STYLE);
    const DWORD exStyle = (DWORD)GetWindowLongPtrW(g_mainWnd, GWL_EXSTYLE);
    AdjustWindowRectEx(&r, style, FALSE, exStyle);
    SetWindowPos(g_mainWnd, NULL, 0, 0, r.right - r.left, r.bottom - r.top,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

static void TickAnimation(HWND hWnd) {
    const ULONGLONG now = GetTickCount64();
    float dt = g_animLastTick ? (float)(now - g_animLastTick) / 1000.0f
                              : (float)ANIM_FRAME_MS / 1000.0f;
    g_animLastTick = now;
    if (dt <= 0.0f) dt = 0.001f;
    if (dt > 0.12f) dt = 0.12f;   // 防止卡顿后跳变

    bool active = false;

    // 1) 按钮悬停渐变（约 120ms）
    struct BtnTarget { int id; HWND hwnd; float target; };
    const BtnTarget targets[] = {
        { 1, g_hBtn1,    g_hoverBtn[1] ? 1.0f : 0.0f },
        { 2, g_hBtn2,    g_hoverBtn[2] ? 1.0f : 0.0f },
        { 3, g_hBtn3,    g_hoverBtn[3] ? 1.0f : 0.0f },
        { 5, g_hLangBtn, g_hoverBtn[5] ? 1.0f : 0.0f },
    };
    const float hoverStep = dt / kHoverSeconds;
    for (const BtnTarget& t : targets) {
        if (t.id < 0 || t.id > 7) continue;
        float& v = g_btnHover[t.id];
        if (v == t.target) continue;
        if (t.target > v) { v += hoverStep; if (v > t.target) v = t.target; }
        else              { v -= hoverStep; if (v < t.target) v = t.target; }
        if (t.hwnd) InvalidateRect(t.hwnd, NULL, FALSE);
        if (v != t.target) active = true;
    }

    // 2) 窗口高度过渡（约 180ms，ease-out）
    if (g_winHT < 1.0f) {
        g_winHT += dt / kWindowSeconds;
        if (g_winHT >= 1.0f) {
            g_winHT = 1.0f;
            ApplyClientHeight(g_winHTo);   // 收尾精确对齐
        }
        else {
            const float e = UiEaseOutCubic(g_winHT);
            ApplyClientHeight((int)(g_winHFrom + (g_winHTo - g_winHFrom) * e + 0.5f));
            active = true;
        }
    }

    // 3) 进度条数值平滑（约 150ms 追上目标）+ 高光扫动
    if (g_progVisible) {
        const double diff = g_progTarget - g_progShown;
        if (diff > 0.25 || diff < -0.25) {
            double k = dt / kProgressSeconds;
            if (k > 1.0) k = 1.0;
            g_progShown += diff * k;
            active = true;
        }
        else if (g_progShown != g_progTarget) {
            g_progShown = g_progTarget;
        }
        // 高光持续从左到右扫过（每轮约 1.1 秒），即使进度长时间不动也看得出没卡死
        g_sheenX += dt / 1.1f;
        if (g_sheenX > 1.35f) g_sheenX = -0.35f;

        // 剩余时间每 0.5 秒才算一次：逐帧计算会因读写速率波动而快速往复跳变
        const ULONGLONG nowTick = GetTickCount64();
        if (nowTick - g_etaLastTick >= 500) {
            g_etaLastTick = nowTick;
            const double frac = g_progShown / 100.0;
            const ULONGLONG elapsed = nowTick - g_progStartTick;
            g_etaText.clear();
            if (g_trayAdded) {
                TraySetTip(tr(L"文件加密工具 — 后台处理中 ", L"File Encryptor - background ")
                           + std::to_wstring((int)(g_progShown + 0.5)) + L"%");
            }
            if (frac > 0.02 && elapsed > 800) {
                const double eta = (double)elapsed / 1000.0 * (1.0 - frac) / frac;
                g_etaText = tr(L" · 预计剩余 ", L" · about ") + FormatEta(eta) + tr(L"", L" left");
            }
        }

        active = true;
        InvalidateRect(hWnd, NULL, FALSE);
    }

    if (!active) {
        KillTimer(hWnd, ANIM_TIMER_ID);
        g_animRunning = false;
    }
}

LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE: {
        g_mainWnd = hWnd;
        SetWindowTextW(hWnd, tr(L"文件加密工具", L"File Encryptor").c_str());

        HFONT uiFont = UiFont(UiPx(15), false);   // 与自绘文字同尺寸，供无障碍/IME 查询

        // 使用 owner-draw 按钮以便绘制圆角，符合 WinUI 3 风格。
        // 坐标先给 0，稍后由 LayoutMainControls() 按当前 DPI 统一摆放。
        // WS_TABSTOP 让按钮进入键盘焦点序列（主窗口自己处理 Tab，没有对话框管理器）。
        const DWORD btnStyle = WS_VISIBLE | WS_CHILD | BS_OWNERDRAW | WS_TABSTOP;
        HWND hBtn1 = CreateWindowW(L"BUTTON", tr(L"加密文件", L"Encrypt file").c_str(), btnStyle, 0, 0, 0, 0, hWnd, (HMENU)1, GetModuleHandle(NULL), NULL);
        HWND hBtn2 = CreateWindowW(L"BUTTON", tr(L"解密文件", L"Decrypt file").c_str(), btnStyle, 0, 0, 0, 0, hWnd, (HMENU)2, GetModuleHandle(NULL), NULL);
        HWND hBtn3 = CreateWindowW(L"BUTTON", tr(L"安全删除", L"Secure delete").c_str(), btnStyle, 0, 0, 0, 0, hWnd, (HMENU)3, GetModuleHandle(NULL), NULL);
        // 右上角设置按钮（齿轮图标），同样 owner-draw 以保持风格一致；
        // 文本不显示，只给无障碍工具朗读，所以这里就要写好。
        HWND hLang = CreateWindowW(L"BUTTON", tr(L"设置", L"Settings").c_str(), btnStyle, 0, 0, 0, 0, hWnd, (HMENU)5, GetModuleHandle(NULL), NULL);
        g_hBtn1 = hBtn1;
        g_hBtn2 = hBtn2;
        g_hBtn3 = hBtn3;
        g_hLangBtn = hLang;

        // 按钮自己跟踪鼠标悬停（父窗口在鼠标位于子控件上时收不到 WM_MOUSEMOVE）
        if (hBtn1) SetWindowSubclass(hBtn1, MainBtnSubclassProc, 1, 0);
        if (hBtn2) SetWindowSubclass(hBtn2, MainBtnSubclassProc, 2, 0);
        if (hBtn3) SetWindowSubclass(hBtn3, MainBtnSubclassProc, 3, 0);
        if (hLang) SetWindowSubclass(hLang, MainBtnSubclassProc, 5, 0);

        if (uiFont) {
            SendMessageW(hBtn1, WM_SETFONT, (WPARAM)uiFont, TRUE);
            SendMessageW(hBtn2, WM_SETFONT, (WPARAM)uiFont, TRUE);
            if (hBtn3) SendMessageW(hBtn3, WM_SETFONT, (WPARAM)uiFont, TRUE);
            if (g_hLangBtn) SendMessageW(g_hLangBtn, WM_SETFONT, (WPARAM)uiFont, TRUE);
        }

        // 进度条不创建子控件：在 WM_PAINT 里自绘（绿色填充 + 白色扫光 + 下方进度/剩余时间）

        // 长文件名 tooltip：TTF_TRACK 由 WM_MOUSEMOVE 手工控制位置与显隐
        g_tipWnd = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, NULL,
                                   WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                                   CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                                   hWnd, NULL, GetModuleHandle(NULL), NULL);
        if (g_tipWnd) {
            TOOLINFOW ti = {};
            ti.cbSize = sizeof(ti);
            ti.uFlags = TTF_TRACK | TTF_ABSOLUTE;
            ti.hwnd = hWnd;
            ti.uId = 1;
            ti.lpszText = g_tipText.data();
            SendMessageW(g_tipWnd, TTM_ADDTOOLW, 0, (LPARAM)&ti);
            // 长路径限制提示宽度，避免 tooltip 长得超出屏幕
            SendMessageW(g_tipWnd, TTM_SETMAXTIPWIDTH, 0, (LPARAM)UiPx(520));
        }

        // 按 DPI 缩放的初始布局（不能等 WM_SIZE：125%/150% 下会先闪一下旧坐标）
        LayoutMainControls(hWnd);

        // 接受文件拖拽
        DragAcceptFiles(hWnd, TRUE);
        // 「安全删除」按钮单独注册 OLE 拖放目标：只有这样才能在拖拽**经过**时
        // 收到 DragEnter/DragOver，做出「松开删除」的实时反馈。
        // WM_DROPFILES 只在松手那一刻触发，做不出这种效果。
        RegisterDeleteDropTarget(hWnd, hBtn3);

        // 主窗口使用 DWM 圆角 + 跟随系统的深色标题栏
        UiApplyFrame(hWnd, true, UiIsDark());

        // 命令行/右键菜单进来的请求：等窗口建好再处理
        if (g_hasPendingLaunch) PostMessageW(hWnd, WM_APP_LAUNCH, 0, 0);
        break;
    }

    case WM_DRAWITEM: {
        LPDRAWITEMSTRUCT pdis = (LPDRAWITEMSTRUCT)lParam;
        if (pdis && pdis->CtlType == ODT_BUTTON) {
            RECT rc = pdis->rcItem;
            const UiPalette& c = UiColors();

            const BOOL isPressed = (pdis->itemState & ODS_SELECTED) != 0;
            const BOOL isDisabled = (pdis->itemState & ODS_DISABLED) != 0;
            const int ctlId = GetDlgCtrlID(pdis->hwndItem);

            // 动画中的悬停插值（0..1），而不是布尔跳变；
            // 缓动与其它过渡统一走 UiEaseOutCubic，短距离过渡也能看出“减速”手感
            const float hover = (ctlId >= 0 && ctlId <= 7)
                                    ? UiEaseOutCubic(g_btnHover[ctlId]) : 0.0f;

            // 主操作按钮使用强调色（加密/解密），其余使用标准按钮色
            const bool isPrimary = (ctlId == 1 || ctlId == 2);
            const bool isDelete = (ctlId == 3);

            COLORREF fill, textColor, borderColor;
            if (isDelete && g_dropOnDelete) {
                // 有文件正拖在按钮上：用危险色高亮，配合「松开删除」文案
                fill = c.danger;
                textColor = c.onAccent;
                borderColor = c.danger;
            }
            else if (isPrimary) {
                fill = isPressed ? c.accentPressed : UiBlend(c.accent, c.accentHover, hover);
                textColor = c.onAccent;
                borderColor = fill;
            }
            else {
                fill = isPressed ? c.controlPressed : UiBlend(c.control, c.controlHover, hover);
                textColor = c.text;
                borderColor = UiBlend(c.border, c.textMuted, hover);
            }
            if (isDisabled) {
                fill = c.control;
                textColor = c.textMuted;
                borderColor = c.border;
            }

            RECT inner = rc;
            const bool smallBtn = (ctlId == 5);
            InflateRect(&inner,
                        smallBtn ? -UiPx(1) : -UiPx(2),
                        smallBtn ? -UiPx(1) : -UiPx(3));

            // 按钮自绘也走双缓冲：悬停动画每 15ms 重绘一次，直接画屏幕 DC 会闪
            UiDoubleBuffer buffer(pdis->hDC, rc);
            HDC dc = buffer.Dc();

            // 先把整个控件铺成父窗口底色：圆角之外才不会留下未绘制区域或被裁掉的描边
            UiFillRect(dc, rc, c.bg);
            UiDrawRoundRect(dc, inner, smallBtn ? UiPx(6) : UiPx(10), true, fill, true, borderColor);

            wchar_t buf[128] = { 0 };
            GetWindowTextW(pdis->hwndItem, buf, _countof(buf));
            RECT layoutRect = rc;
            if (ctlId == 5) {
                // 设置按钮：绘制齿轮图标（Segoe Fluent Icons）
                HFONT iconFont = UiIconFont(UiPx(15));
                if (iconFont) {
                    UiDrawTextLine(dc, L"\uE713", layoutRect, iconFont, textColor,
                                   DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                }
            }
            else {
                // 三个主操作按钮是"分裂按钮"：左侧点=选文件，右侧 ▾=选文件夹
                const bool splitBtn = (ctlId == 1 || ctlId == 2 || ctlId == 3);
                RECT textRect = layoutRect;
                if (splitBtn) {
                    textRect.right -= UiPx(kMainBtnChev);
                    // 分隔线
                    const int sx = rc.right - UiPx(kMainBtnChev);
                    RECT sep{ sx, rc.top + UiPx(11), sx + 1, rc.bottom - UiPx(11) };
                    UiFillRect(dc, sep, UiBlend(fill, textColor, 0.35f));
                }
                // 文字用常规字重 + 灰度抗锯齿：
                // 常规字重在中文界面下更清爽（半粗体会让笔画粘连）；
                // 灰度抗锯齿是因为 ClearType 在饱和蓝底上会有明显彩边
                UiDrawTextLine(dc, buf, textRect,
                               UiFont(smallBtn ? UiPx(13) : UiPx(15), false, isPrimary),
                               textColor, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                if (splitBtn) {
                    if (HFONT cf = UiIconFont(UiPx(10))) {
                        RECT chevRc{ rc.right - UiPx(kMainBtnChev), rc.top,
                                     rc.right, rc.bottom };
                        UiDrawTextLine(dc, L"\uE70D", chevRc, cf, textColor,
                                       DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                    }
                }
            }

            // 键盘焦点环：owner-draw 按钮没有系统默认的焦点矩形，必须自己画，
            // 否则用 Tab 移动焦点时完全看不出焦点在哪个按钮上。
            // 强调色/危险色底面上用 onAccent 描边，标准按钮上用 accent。
            if (g_showFocusRing &&
                (pdis->itemState & ODS_FOCUS) != 0 &&
                (pdis->itemState & ODS_NOFOCUSRECT) == 0) {
                const COLORREF ring = (isPrimary || (isDelete && g_dropOnDelete))
                                          ? c.onAccent : c.accent;
                RECT focusRc = inner;
                InflateRect(&focusRc, -UiPx(4), -UiPx(4));
                UiDrawRoundRect(dc, focusRc, smallBtn ? UiPx(3) : UiPx(6),
                                false, c.bg, true, ring);
            }
            return 0;
        }
        break;
    }

    case WM_KEYDOWN:
        // 窗口重新激活后焦点可能落在主窗口本身（不是某个按钮）：
        // 这时按 Tab 先把焦点送进按钮组，键盘操作才不会“卡住”。
        if (wParam == VK_TAB) {
            SetFocusRingFromKeyboard(true);   // 键盘操作：显示焦点环
            const bool backwards = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (HWND target = MainButtonById(backwards ? 5 : 1)) SetFocus(target);
            return 0;
        }
        return DefWindowProcW(hWnd, msg, wParam, lParam);

    case WM_LBUTTONDOWN: {
        SetFocusRingFromKeyboard(false);
        std::vector<TaskRowItem> tasks;
        SnapshotRows(tasks);
        if (!tasks.empty()) {
            RECT rc;
            GetClientRect(hWnd, &rc);
            const POINT pt = { (int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam) };

            const RECT toggle = TaskToggleRect(rc);
            if (PtInRect(&toggle, pt)) {
                g_taskListExpanded = !g_taskListExpanded;
                if (!g_taskListExpanded) g_taskScroll = 0;
                ClampTaskScroll();
                g_taskRowsApplied = VisibleTaskRows();
                SetBusyLayout(g_progVisible);
                InvalidateRect(hWnd, NULL, FALSE);
                return 0;
            }

            std::vector<RECT> rows;
            RECT overflow = {};
            TaskRowRects(rc, tasks, rows, overflow);
            for (size_t i = 0; i < rows.size(); ++i) {
                if (!PtInRect(&rows[i], pt)) continue;
                const size_t cgi = (size_t)TaskRowIndex((int)i);
                // 正在覆写的安全删除不给「放弃」：停下会留下半损文件，不如做完
                const bool canCancel = !(cgi < tasks.size() && tasks[cgi].running &&
                                         tasks[cgi].kind == TaskKind::SecureDelete);
                const RECT cr = TaskCancelRect(rows[i]);
                if (canCancel && PtInRect(&cr, pt)) {
                    CancelRowAt(TaskRowIndex((int)i));
                    if (g_mainWnd) PostMessageW(g_mainWnd, WM_APP_QUEUE_CHANGED, 0, 0);
                    return 0;
                }
                // 拖动排序：只有"还没开始"的文件能拖
                {
                    const size_t gi = (size_t)TaskRowIndex((int)i);
                    if (gi < tasks.size() && !tasks[gi].running) {
                        g_taskDragActive = true;
                        g_taskDragFrom   = (int)gi;
                        g_taskDropRow    = (int)gi;
                    }
                    SetCapture(hWnd);
                }
                return 0;
            }
        }
        break;
    }

    case WM_LBUTTONUP: {
        if (g_taskDragActive) {
            g_taskDragActive = false;
            g_taskDropRow = -1;
            ReleaseCapture();
            RECT rc;
            GetClientRect(hWnd, &rc);
            std::vector<TaskRowItem> tasks;
            SnapshotRows(tasks);
            std::vector<RECT> rows;
            RECT overflow = {};
            TaskRowRects(rc, tasks, rows, overflow);
            if (g_taskDropRow >= 0 && g_taskDropRow < (int)rows.size() &&
                g_taskDropRow != g_taskDragFrom) {
                MoveRow(g_taskDragFrom, TaskRowIndex(g_taskDropRow));
            }
            g_taskDragFrom = -1;
            g_taskDropRow  = -1;
            g_taskHotRow  = -1;
            InvalidateRect(hWnd, NULL, FALSE);
            return 0;
        }
        break;
    }

    case WM_MOUSEMOVE: {
        // 拖动排序：实时算出当前指针落在第几行，用来画插入位置的粗线
        if (g_taskDragActive) {
            std::vector<TaskRowItem> dt;
            SnapshotRows(dt);
            RECT drc;
            GetClientRect(hWnd, &drc);
            std::vector<RECT> drows;
            RECT dov = {};
            TaskRowRects(drc, dt, drows, dov);
            const POINT dpt = { (int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam) };
            int target = -1;
            if (!drows.empty()) {
                if (dpt.y <= drows.front().top) target = 0;
                else if (dpt.y >= drows.back().bottom) target = (int)drows.size() - 1;
                else {
                    for (size_t i = 0; i < drows.size(); ++i) {
                        if (PtInRect(&drows[i], dpt)) { target = (int)i; break; }
                    }
                }
            }
            if (target != g_taskDropRow) {
                g_taskDropRow = target;
                InvalidateRect(hWnd, NULL, FALSE);
            }
        }
        // 任务清单的悬停高亮（小三角 / 行 / 放弃按钮）
        {
            std::vector<TaskRowItem> tasks;
            SnapshotRows(tasks);
            int  hotRow = -1, hotCancel = -1;
            bool hotToggle = false;
            if (!tasks.empty()) {
                RECT rc;
                GetClientRect(hWnd, &rc);
                const POINT pt = { (int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam) };
                const RECT toggle = TaskToggleRect(rc);
                hotToggle = PtInRect(&toggle, pt) != 0;
                std::vector<RECT> rows;
                RECT overflow = {};
                TaskRowRects(rc, tasks, rows, overflow);
                for (size_t i = 0; i < rows.size(); ++i) {
                    if (!PtInRect(&rows[i], pt)) continue;
                    hotRow = (int)i;
                    const RECT cr = TaskCancelRect(rows[i]);
                    if (PtInRect(&cr, pt)) hotCancel = (int)i;
                    break;
                }
            }
            if (hotRow != g_taskHotRow || hotCancel != g_taskHotCancel ||
                hotToggle != g_taskHotToggle) {
                g_taskHotRow    = hotRow;
                g_taskHotCancel = hotCancel;
                g_taskHotToggle = hotToggle;
                InvalidateRect(hWnd, NULL, FALSE);
            }
        }

        // 按钮悬停由各自的子类化过程（MainBtnSubclassProc）负责：
        // 鼠标位于子控件之上时，父窗口根本收不到 WM_MOUSEMOVE。
        // 父窗口这里只需要：长文件名的 tooltip + 跟踪鼠标离开事件。
        UpdateFileNameTooltip(hWnd, (int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam));

        if (!g_trackingMouse) {
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hWnd, 0 };
            TrackMouseEvent(&tme);
            g_trackingMouse = true;
        }
        break;
    }

    case WM_MOUSELEAVE: {
        // 清除 hover 状态，交给动画定时器平滑淡出
        g_trackingMouse = false;
        HideFileNameTooltip();
        break;
    }

    case WM_ACTIVATE:
        // 窗口失去激活时（切到别的程序/弹窗）track tooltip 不会自动消失，这里手工收起。
        // 其余情况必须交回 DefWindowProc：窗口重新激活后的置焦由它负责。
        if (LOWORD(wParam) == WA_INACTIVE) HideFileNameTooltip();
        return DefWindowProcW(hWnd, msg, wParam, lParam);

    case WM_DROPFILES: {
        HDROP hDrop = (HDROP)wParam;
        UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, NULL, 0);
        if (count == 0) { DragFinish(hDrop); break; }

        std::vector<std::wstring> files;
        for (UINT i = 0; i < count; ++i) {
            wchar_t buf[MAX_PATH];
            if (DragQueryFileW(hDrop, i, buf, MAX_PATH)) {
                std::wstring p(buf);
                DWORD attrs = GetFileAttributesW(p.c_str());
                if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
                    CollectFilesRecursive(p, files);
                }
                else {
                    files.push_back(p);
                }
            }
        }
        DragFinish(hDrop);

        if (files.empty()) break;

        // 注意：这里**不再**拦截“已有任务正在运行”。
        // 再次创建任务会进入队列，由 worker 顺序处理，进度条下方显示“已完成 x / y”。

        // 检测文件类型：是否包含 .enc（加密文件）或普通文件
        bool hasEnc = false, hasPlain = false;
        for (const auto& p : files) {
            if (p.size() >= 4 && p.substr(p.size() - 4) == L".enc") hasEnc = true;
            else hasPlain = true;
        }
        // 不能同时包含加密文件和普通文件（要求用户分开操作）
        if (hasEnc && hasPlain) {
            ShowUiMessage(hWnd, UiIcon::Error, tr(L"错误", L"Error"),
                          tr(L"包含加密文件和普通文件，请分别拖拽进行加密或解密。",
                             L"Contains encrypted and plain files; drag separately for encrypt/decrypt."),
                          false);
            break;
        }

        // 密码收集策略：
        // - 全部为 .enc（解密）：询问是逐文件输入密码，还是统一使用同一密码
        // - 全部为普通文件（加密）：询问是否对所有文件使用同一密码
        std::vector<std::string> perFilePasswords; // 为空表示使用 pwd_single
        std::string pwd_single;
        std::vector<Protection> perFileProts;      // 与 perFilePasswords 同序
        Protection prot_single;

        // 诱饵（可否认加密）只对单文件提供：批量时若每个文件各配一份，交互过重
        std::wstring decoyFile;
        std::string  decoyPwd;
        if (hasEnc) {
            // ---- 解密：每个文件独立走「锁定检查 -> 校验 -> 扣减 -> 重试」 ----
            if (files.size() == 1) {
                std::wstring blocked;
                const PwdCollect r = CollectDecryptPassword(hWnd, files[0], pwd_single, blocked);
                if (r == PwdCollect::Cancelled) {  break; }
                if (r == PwdCollect::Blocked) {
                    ShowUiMessage(hWnd, UiIcon::Error, tr(L"无法解密", L"Cannot decrypt"),
                                  files[0] + L"\n" + blocked, true);
                    break;
                }
            }
            else {
                // 批量提示：带提示音并强制置顶，避免被其他窗口覆盖
                UiMessage prompt;
                prompt.caption = tr(L"批量解密", L"Batch decrypt");
                prompt.text = tr(L"检测到全部为加密文件(.enc)。\n注意：每个文件可能使用不同密码。\n\n选择“是”在每个文件上分别输入密码；选择“否”使用相同密码尝试解密所有文件。",
                                 L"Detected .enc files; each may require a different password.\n\nChoose Yes to enter a password for each file; choose No to try the same password for all.");
                prompt.icon = UiIcon::Question;
                prompt.buttons = MB_YESNO;
                prompt.topmost = true;
                prompt.sound = true;

                if (UiShowMessage(hWnd, prompt) == IDYES) {
                    // 逐文件校验；被锁定或次数用尽的文件会被剔除，不进入处理队列
                    std::vector<std::wstring> keptFiles;
                    std::vector<std::string> keptPwd;
                    bool cancelled = false;
                    for (size_t i = 0; i < files.size(); ++i) {
                        std::string onepwd;
                        std::wstring blocked;
                        const PwdCollect r = CollectDecryptPassword(hWnd, files[i], onepwd, blocked);
                        if (r == PwdCollect::Cancelled) { cancelled = true; break; }
                        if (r == PwdCollect::Blocked) {
                            ShowUiMessage(hWnd, UiIcon::Error, tr(L"无法解密", L"Cannot decrypt"),
                                          files[i] + L"\n" + blocked, true);
                            continue;
                        }
                        keptFiles.push_back(files[i]);
                        keptPwd.push_back(onepwd);
                    }
                    if (cancelled) {  break; }
                    if (keptFiles.empty()) {
                        break;
                    }
                    files = keptFiles;
                    perFilePasswords = keptPwd;
                }
                else {
                    // 所有文件使用同一密码：只以第一个文件为准做校验与重试。
                    // 取舍：避免为 N 个文件逐个弹框；其余文件若密码不同，会在实际解密
                    // 失败时于 worker 中各自扣减次数（见 StartProcessing 里的对应注释）。
                    std::wstring blocked;
                    const PwdCollect r = CollectDecryptPassword(hWnd, files[0], pwd_single, blocked);
                    if (r == PwdCollect::Cancelled) {  break; }
                    if (r == PwdCollect::Blocked) {
                        ShowUiMessage(hWnd, UiIcon::Error, tr(L"无法解密", L"Cannot decrypt"),
                                      files[0] + L"\n" + blocked, true);
                        break;
                    }
                }
            }
        }
        else {
            // ---- 加密：密码框里可以同时配置防暴力破解策略 ----
            if (files.size() == 1) {
                // 单文件加密：要求确认密码
                if (!CollectEncryptPassword(hWnd, files[0], pwd_single, prot_single, true,
                                            !Settings().decoyDisabled, &decoyFile, &decoyPwd)) {
                    break;
                }
            }
            else {
                // 批量提示：带提示音并强制置顶，避免被其他窗口覆盖
                UiMessage prompt;
                prompt.caption = tr(L"批量加密", L"Batch encrypt");
                prompt.text = tr(L"检测到全部为普通文件。\n\n是否为所有文件使用相同密码？\n选择“是”将对所有文件使用相同密码（需要确认）；\n选择“否”将为每个文件单独设置密码。",
                                 L"Detected plain files.\n\nUse the same password for all files?\nYes requires one confirmation; No prompts for each file.");
                prompt.icon = UiIcon::Question;
                prompt.buttons = MB_YESNO;
                prompt.topmost = true;
                prompt.sound = true;

                if (UiShowMessage(hWnd, prompt) == IDYES) {
                    if (!CollectEncryptPassword(hWnd, files[0], pwd_single, prot_single, true)) {
                        break;
                    }
                }
                else {
                    bool cancelled = false;
                    for (size_t i = 0; i < files.size(); ++i) {
                        std::string onepwd;
                        Protection oneprot;
                        if (!CollectEncryptPassword(hWnd, PasswordSubtitle(files[i], i, files.size()),
                                                    onepwd, oneprot, true)) {
                            cancelled = true;
                            break;
                        }
                        perFilePasswords.push_back(onepwd);
                        perFileProts.push_back(oneprot);
                    }
                    if (cancelled) {  break; }
                }
            }
        }

        StartProcessing(files, perFilePasswords, pwd_single, perFileProts, prot_single,
                        decoyFile, decoyPwd);
        break;
    }

    case WM_SIZE: {
        // 尺寸/DPI 变化后重新摆放按钮；布局只有 LayoutMainControls 一处实现。
        LayoutMainControls(hWnd);
        InvalidateRect(hWnd, NULL, FALSE);
        break;
    }

    case WM_ERASEBKGND:
        return 1; // 背景由 WM_PAINT 完整绘制（深色模式）

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hWnd, &ps);
        RECT rc;
        GetClientRect(hWnd, &rc);
        const UiPalette& c = UiColors();

        {
            // 整帧先画到内存 DC，最后一次性贴上，避免逐元素绘制产生频闪
            UiDoubleBuffer buffer(hdc, rc);
            HDC dc = buffer.Dc();

            UiFillRect(dc, rc, c.bg);

            // 自绘进度条：上方文件名 + 绿色填充/白色扫光 + 下方进度与队列计数
            if (g_progVisible) {
                RECT fileRc = {}, bar = {}, info = {};
                ProgressRects(rc, fileRc, bar, info);

                // 进度条上方：当前文件名（不含路径，否则显示不全）。
                // 用半粗体与下面的 45%/剩余时间行拉开层级；超长名用省略号，
                // 完整路径由 tooltip 补足（见 UpdateFileNameTooltip）。
                UiDrawTextLine(dc, g_progFileName, fileRc, UiFont(UiPx(13), false), c.text,
                               DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                // 顶点带一点点圆角即可，不要做成两端半圆
                const int radius = UiPx(3);

                UiDrawRoundRect(dc, bar, radius, true, c.track, true, c.border);

                const double f = g_progShown / 100.0;
                if (f > 0.0001) {
                    RECT fill = bar;
                    fill.right = bar.left + (int)((bar.right - bar.left) * f + 0.5);
                    // 圆角矩形的宽度不能小于两倍圆角，否则两端会被压扁
                    if (fill.right < fill.left + radius * 2) fill.right = fill.left + radius * 2;
                    if (fill.right > bar.right) fill.right = bar.right;
                    UiDrawRoundRect(dc, fill, radius, true, ProgressGreen(), false, ProgressGreen());

                    // 高光只在绿色（已完成）部分内扫动，不跨到空白轨道上
                    const int fillW = fill.right - fill.left;
                    const int halfW = fillW / 4 > UiPx(30) ? fillW / 4 : UiPx(30);
                    UiDrawSheen(dc, fill, radius,
                                (float)fill.left + g_sheenX * (float)fillW, halfW, 90);
                }

                // 下方左侧：45% · 预计剩余 12 秒
                std::wstring line = std::to_wstring((int)(g_progShown + 0.5)) + L"%";
                line += g_etaText;   // 始终只显示预计时间（覆写阶段同样按总工作量推算）
                UiDrawTextLine(dc, line, info, UiFont(UiPx(13), false), c.textMuted,
                               DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

                // 下方右侧：任务队列计数（只有多于一个任务时才显示）
                // 总数必须把“正在执行的那个”也算上：它既不在队列里、也还没计入已完成
                int pending = 0;
                {
                    std::lock_guard<std::mutex> lk(g_queueMutex);
                    pending = (int)g_taskQueue.size();
                }
                const int done  = g_tasksDone.load();
                const int total = done + g_taskRunning.load() + pending;
                if (total > 1) {
                    const std::wstring q = tr(L"已完成 ", L"done ")
                                         + std::to_wstring(done)
                                         + L" / " + std::to_wstring(total);
                    UiDrawTextLine(dc, q, info, UiFont(UiPx(13), false), c.textMuted,
                                   DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
                }
            }

            // 批量任务清单：右下角小三角展开/收起
            {
                std::vector<TaskRowItem> tasks;
                SnapshotRows(tasks);
                if (!tasks.empty()) {
                    const RECT toggle = TaskToggleRect(rc);
                    if (g_taskHotToggle)
                        UiDrawRoundRect(dc, toggle, UiPx(4), true, c.bgAlt, false, c.bgAlt);
                    HFONT chev = UiIconFont(UiPx(11));
                    if (chev) {
                        UiDrawTextLine(dc, g_taskListExpanded ? L"\uE70E" : L"\uE70D", toggle,
                                       chev, c.textMuted,
                                       DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                    }

                    if (g_taskListExpanded) {
                        std::vector<RECT> rows;
                        RECT overflow = {};
                        TaskRowRects(rc, tasks, rows, overflow);
                        for (size_t i = 0; i < rows.size(); ++i) {
                            const size_t gi = (size_t)TaskRowIndex((int)i);
                            if (gi >= tasks.size()) break;
                            const TaskRowItem& t = tasks[gi];
                            const bool running = t.running;
                            if ((int)i == g_taskHotRow)
                                UiDrawRoundRect(dc, rows[i], UiPx(4), true, c.bgAlt, false, c.bgAlt);

                            std::wstring kindTxt =
                                t.kind == TaskKind::SecureDelete ? tr(L"删除", L"Delete")
                              : t.kind == TaskKind::Decrypt      ? tr(L"解密", L"Decrypt")
                                                                  : tr(L"加密", L"Encrypt");
                            RECT trc = rows[i];
                            trc.left += UiPx(6);
                            trc.right -= UiPx(150);
                            UiDrawTextLine(dc, L"[" + kindTxt + L"] " + t.label, trc,
                                           UiFont(UiPx(12), false),
                                           running ? c.text : c.textMuted,
                                           DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

                            std::wstring right;
                            if (running) {
                                // 这一行显示"该文件"的进度，不是整批任务的总进度
                                // 安全删除是多趟覆写：g_progFileDone 跨趟累加，
                                // 所以要用 单趟大小 × 趟数 当分母，否则第一趟就跑满 100%。
                                const uint64_t ft = g_progFileTotal.load();
                                const uint64_t fd = g_progFileDone.load();
                                const int passes = t.passes > 0 ? t.passes : 1;
                                int fp = (ft > 0)
                                           ? (int)(fd * 100 / (ft * (uint64_t)passes))
                                           : (int)(g_progShown + 0.5);
                                if (fp < 0) fp = 0;
                                if (fp > 100) fp = 100;
                                right = std::to_wstring(fp) + L"%";
                            }
                            else {
                                right = tr(L"等待中", L"Queued");
                            }
                            RECT srt = rows[i];
                            srt.left  = srt.right - UiPx(146);
                            srt.right -= UiPx(26);
                            UiDrawTextLine(dc, right, srt, UiFont(UiPx(12), false), c.textMuted,
                                           DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

                            // 行尾「放弃」；正在覆写的安全删除不给放弃（半损文件更糟）
                            const bool showCancel =
                                !(running && t.kind == TaskKind::SecureDelete);
                            if (showCancel) {
                                const RECT cr = TaskCancelRect(rows[i]);
                                if ((int)i == g_taskHotCancel)
                                    UiDrawRoundRect(dc, cr, UiPx(3), true, c.bg, false, c.bg);
                                HFONT xi = UiIconFont(UiPx(10));
                                if (xi)
                                    UiDrawTextLine(dc, L"\uE711", cr, xi, c.textMuted,
                                                   DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                            }
                        }
                        // 拖动排序时，用一条深色粗线标出目标位置
                        if (g_taskDragActive && g_taskDropRow >= 0 &&
                            g_taskDropRow < (int)rows.size() && g_taskDropRow != g_taskDragFrom) {
                            const int thick = UiPx(3);
                            const int y = (g_taskDragFrom < g_taskDropRow)
                                        ? rows[(size_t)g_taskDropRow].bottom - thick / 2
                                        : rows[(size_t)g_taskDropRow].top - thick / 2;
                            RECT line{ rows[0].left + UiPx(4), y,
                                       rows[0].right - UiPx(4), y + thick };
                            UiDrawRoundRect(dc, line, thick / 2, true, c.text, false, c.text);
                        }

                        // 超过一屏时画一条细滚动条（原生 scrollbar 控件在这种自绘弹层里不协调）
                        if ((int)tasks.size() > (int)rows.size() && !rows.empty()) {
                            const int padR = UiPx(kMainSideMargin);
                            RECT track{ rc.right - padR + UiPx(4), rows.front().top,
                                        rc.right - padR + UiPx(8), rows.back().bottom };
                            UiDrawRoundRect(dc, track, UiPx(2), true, c.bgAlt, false, c.bgAlt);
                            const int n = (int)tasks.size();
                            const int shown = (int)rows.size();
                            const int trackH = track.bottom - track.top;
                            int thumbH = trackH * shown / n;
                            if (thumbH < UiPx(16)) thumbH = UiPx(16);
                            int maxScroll = n - shown;
                            int thumbY = track.top;
                            if (maxScroll > 0)
                                thumbY = track.top + (trackH - thumbH) * g_taskScroll / maxScroll;
                            RECT thumb{ track.left, thumbY, track.right, thumbY + thumbH };
                            UiDrawRoundRect(dc, thumb, UiPx(2), true, c.textMuted, false, c.textMuted);
                        }
                    }
                }
            }
        }

        EndPaint(hWnd, &ps);
        return 0;
    }

    case WM_SETTINGCHANGE: {
        // lParam 表明变化类别；字体/DPI 变化时重建字体缓存（自动跟随系统字体）
        bool fontMaybeChanged = (lParam == 0);
        if (lParam != 0) {
            const wchar_t* area = reinterpret_cast<const wchar_t*>(lParam);
            if (wcscmp(area, L"WindowMetrics") == 0 || wcscmp(area, L"windows") == 0) {
                fontMaybeChanged = true;
            }
        }
        if (fontMaybeChanged) {
            UiFontsReload();
            // 换了系统字体后按钮文字宽度会变，窗口宽度/按钮位置要一起重算，
            // 否则中文→更宽的英文字体时按钮文字会被裁掉。
            ApplyMainWindowWidth();
            LayoutMainControls(hWnd);
        }

        if (UiThemeRefresh()) UiApplyFrame(hWnd, true, UiIsDark());
        InvalidateMainControls();
        break;
    }

    case WM_THEMECHANGED:
        if (UiThemeRefresh()) UiApplyFrame(hWnd, true, UiIsDark());
        InvalidateMainControls();
        break;

    case WM_COMMAND: {
        const int id = LOWORD(wParam);

        // 设置按钮
        if (id == 5) {
            ShowSettingsDialog(hWnd);
            break;
        }

        // 安全删除：选文件 -> 二次确认 -> 入队（与加解密共用批量/进度/托盘）
        if (id == 3) {
            const bool folderMode = PickFolderModeRequested();
            std::vector<std::wstring> picked = PickFilesOrFolder(hWnd, folderMode);
            if (picked.empty()) {
                break;
            }
            ConfirmAndSecureDelete(hWnd, std::move(picked));
            break;
        }

        if (id == 1 || id == 2) { // 加密 / 解密（支持多选）
            const bool encrypting = (id == 1);

            const bool folderMode = PickFolderModeRequested();
            std::vector<std::wstring> picked = PickFilesOrFolder(hWnd, folderMode);
            if (picked.empty()) {  break; }

            // 解密必须全是 .enc 文件
            if (!encrypting) {
                bool allEnc = true;
                for (const auto& p : picked) {
                    if (p.size() < 4 || p.substr(p.size() - 4) != L".enc") { allEnc = false; break; }
                }
                if (!allEnc) {
                    ShowUiMessage(hWnd, UiIcon::Error, tr(L"错误", L"Error"),
                                  tr(L"解密只能选择 .enc 加密文件！",
                                     L"You can only select .enc files to decrypt!"), false);
                    break;
                }
            }

            // 直接走拖放的整条流程：逐个收集密码、批量排队、进度条、后台托盘
            // 全都复用，选中多个文件就是一批任务。
            PostFilesAsDrop(hWnd, picked);
            break;
        }

        break;
    }

    case WM_CLOSE: {
        // 防误触：有任务在跑时先确认，避免手滑关掉正在处理的文件
        if (g_workerRunning && !g_runInBackground) {
            UiMessage m;
            m.caption = tr(L"任务尚未结束", L"Task still running");
            m.text = tr(
                L"当前还有加/解密任务正在执行。\n\n"
                L"「放弃操作并关闭」：立即关闭，未完成的输出文件会被删除\n"
                L"「后台运行」：转入后台继续处理，完成后自动退出\n"
                L"「取消」：返回程序，继续等待任务完成",
                L"A file encryption/decryption task is still running.\n\n"
                L"Give up and close: close now, incomplete output files are removed\n"
                L"Run in background: keep processing, exit automatically when finished\n"
                L"Cancel: go back and wait for the task to finish");
            m.icon = UiIcon::Warning;
            m.buttons = MB_YESNOCANCEL;
            // 左 -> 右：强制关闭 / 后台运行 / 取消。
            // 蓝色主按钮放在“取消”上——破坏性操作不该是默认高亮的那一个，否则仍然容易误触。
            m.labels = { tr(L"放弃操作并关闭", L"Give up and close"),
                         tr(L"后台运行", L"Run in background"),
                         tr(L"取消", L"Cancel") };
            m.primaryId = IDCANCEL;
            m.topmost = true;
            m.sound = true;
            const int r = UiShowMessage(hWnd, m);
            if (r == IDYES) {
                // 强制关闭：直接销毁窗口，进程退出时工作线程一并结束
                DestroyWindow(hWnd);
            }
            else if (r == IDNO) {
                g_runInBackground = true;
                ShowWindow(hWnd, SW_HIDE);
                TrayAdd();   // 后台运行：托盘上留个入口，并能看到进度
            }
            return 0;   // 取消（或处理完毕）都不再继续默认关闭流程
        }
        // 没有任务在跑：必须显式 DestroyWindow。
        // 不能靠 break 落到 DefWindowProc——本 WndProc 的兜底是 return 0，
        // 窗口不会被销毁，结果就是程序关不掉。
        DestroyWindow(hWnd);
        return 0;
    }

    case WM_APP_BACKGROUND_DONE:
        // 后台任务结束。若此时完成提示弹窗还开着，不能立刻销毁主窗口：
        // 弹窗的模态循环会继续派发消息，提前销毁会把弹窗一起带走，用户根本来不及看。
        if (UiModalDepth() > 0) {
            g_pendingBackgroundExit = true;
            SetTimer(hWnd, TIMER_BG_EXIT, 200, NULL);
        }
        else {
            TrayRemove();
            DestroyWindow(hWnd);
        }
        return 0;

    case WM_APP_TRAY: {
        const UINT ev = (UINT)lParam;
        if (ev == WM_LBUTTONUP || ev == WM_LBUTTONDBLCLK) {
            RestoreFromTray(hWnd);
        }
        else if (ev == WM_RBUTTONUP) {
            HMENU menu = CreatePopupMenu();
            AppendMenuW(menu, MF_STRING, 1, tr(L"显示主窗口", L"Show window").c_str());
            AppendMenuW(menu, MF_STRING, 2, tr(L"退出", L"Exit").c_str());
            POINT pt = {};
            GetCursorPos(&pt);
            SetForegroundWindow(hWnd);
            const int cmd = (int)TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                                pt.x, pt.y, 0, hWnd, NULL);
            DestroyMenu(menu);
            if (cmd == 1) RestoreFromTray(hWnd);
            else if (cmd == 2) { TrayRemove(); DestroyWindow(hWnd); }
        }
        return 0;
    }

    case WM_DESTROY:
        // tooltip 是主窗口的子窗口，会随主窗口一起销毁；这里只清状态，
        // 避免后续消息继续往已经无效的句柄发消息。
        g_tipWnd = NULL;
        g_tipActive = false;
        TrayRemove();
        UiThemeShutdown();
        PostQuitMessage(0);
        break;

    case WM_COPYDATA: {
        // 另一个实例（右键菜单为每个文件各起一个进程）把清单转发过来
        const COPYDATASTRUCT* cds = (const COPYDATASTRUCT*)lParam;
        LaunchRequest req;
        if (cds && cds->dwData == kLaunchCopyDataId &&
            UnpackLaunch((const BYTE*)cds->lpData, cds->cbData, req) &&
            !req.files.empty()) {
            QueueLaunchFiles(hWnd, req.files, (int)req.kind);   // 等这一波进程到齐再一起处理
            return TRUE;
        }
        return FALSE;
    }
    case WM_APP_LAUNCH: {
        std::vector<std::wstring> files;
        int kind = 0;
        {
            std::lock_guard<std::mutex> lk(g_dropMutex);
            files = std::move(g_pendingLaunch);
            kind = g_pendingKind;
        }
        QueueLaunchFiles(hWnd, files, kind);   // 与转发的请求合并成一批
        return 0;
    }
    case WM_APP_SECURE_DELETE_DROP: {
        // 有文件被拖到「安全删除」按钮上并松开。清单由 Drop() 先存好再通知，
        // 这里取出来走与按钮点击完全相同的确认流程。
        std::vector<std::wstring> files;
        {
            std::lock_guard<std::mutex> lk(g_dropMutex);
            files = std::move(g_droppedForDelete);
            g_droppedForDelete.clear();
        }
        if (!files.empty()) ConfirmAndSecureDelete(hWnd, std::move(files));
        return 0;
    }
    case WM_APP_QUEUE_CHANGED: {
        std::vector<TaskRowItem> tasks;
        SnapshotRows(tasks);
        // 队列里的文件数 >= 2 就自动展开清单
        if (tasks.size() >= 2) g_taskListExpanded = true;
        ClampTaskScroll();
        if (tasks.empty()) {
            g_taskListExpanded = false;
            g_taskHotRow = g_taskHotCancel = -1;
            g_taskDragActive = false;
            KillTimer(hWnd, TASK_TIMER_ID);
        }
        else {
            SetTimer(hWnd, TASK_TIMER_ID, 400, NULL);
        }
        SetBusyLayout(g_progVisible);
        InvalidateRect(hWnd, NULL, FALSE);
        return 0;
    }
    case WM_APP_SET_FILE: {
        LPWSTR path = (LPWSTR)lParam;
        if (path) {
            g_progFilePath = path;
            g_progFileName = FileNameOf(g_progFilePath);
            delete[] path;
        }
        HideFileNameTooltip();
        InvalidateRect(hWnd, NULL, FALSE);
        break;
    }
    case WM_APP_SHOW_MESSAGE: {
        UiMessagePayload* payload = (UiMessagePayload*)lParam;
        if (payload) {
            ShowUiMessage(hWnd, payload->icon, payload->caption, payload->text, payload->topmost);
            delete payload;
        }
        break;
    }
    case WM_APP_SHOW_PROGRESS: {
        const BOOL show = (wParam != 0);
        // 空闲时窗口是紧凑的；开始/结束任务时在两种高度之间过渡，避免留下大片空白
        SetBusyLayout(show != 0);
        HideFileNameTooltip();   // 文件名行要变/消失，先把旧 tooltip 收起来
        if (show) {
            g_progShown = 0.0;
            g_progTarget = 0.0;
            g_sheenX = -0.35f;
            g_progStartTick = GetTickCount64();   // 用于估算剩余时间
            g_etaLastTick = 0;
            g_etaText.clear();
            // 清掉上一批任务的文件名，避免新任务开始瞬间还显示旧文件
            g_progFileName.clear();
            g_progFilePath.clear();
            g_progVisible = true;
        }
        else {
            // 收尾：直接对齐到目标值，避免进度条停在半路
            g_progShown = g_progTarget;
            g_progVisible = false;
            g_progFileName.clear();
            g_progFilePath.clear();
        }
        StartAnimation();
        break;
    }
    case WM_APP_UPDATE_PROGRESS: {
        // 只更新目标值；实际显示由动画定时器平滑逼近
        g_progTarget = (double)(int)wParam;
        StartAnimation();
        break;
    }

    case WM_APP_ASK_OUTPUT_PATH:
        return HandleAskOutputPath(hWnd, lParam);

    case WM_MOUSEWHEEL: {
        // 清单超过一屏：滚轮翻页（只在展开且指针落在清单区域时生效）
        if (g_taskListExpanded) {
            std::vector<TaskRowItem> tasks;
            SnapshotRows(tasks);
            if ((int)tasks.size() > kTaskMaxRows) {
                POINT pt = { (int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam) };
                ScreenToClient(hWnd, &pt);
                RECT rc;
                GetClientRect(hWnd, &rc);
                std::vector<RECT> rows;
                RECT dummy = {};
                TaskRowRects(rc, tasks, rows, dummy);
                if (!rows.empty() && pt.y >= rows.front().top && pt.y <= rc.bottom) {
                    const int delta = GET_WHEEL_DELTA_WPARAM(wParam) / WHEEL_DELTA;
                    const int shown = (int)rows.size();
                    const int maxScroll = (int)tasks.size() - shown;
                    g_taskScroll -= delta;
                    if (g_taskScroll < 0) g_taskScroll = 0;
                    if (g_taskScroll > maxScroll) g_taskScroll = maxScroll;
                    InvalidateRect(hWnd, NULL, FALSE);
                    return 0;
                }
            }
        }
        break;
    }

    case WM_TIMER: {
        if (wParam == TIMER_LAUNCH_GROUP) {
            // 这一波启动请求已经到齐：合并成一次确认、一个任务
            KillTimer(hWnd, TIMER_LAUNCH_GROUP);
            std::vector<std::wstring> files;
            int kind = 0;
            {
                std::lock_guard<std::mutex> lk(g_dropMutex);
                files = std::move(g_launchFiles);
                g_launchFiles.clear();
                kind = g_launchKind;
            }
            DispatchLaunch(hWnd, files, kind);
            return 0;
        }
        if (wParam == TIMER_BG_EXIT) {
            if (UiModalDepth() == 0) {   // 弹窗已关，可以退出了
                KillTimer(hWnd, TIMER_BG_EXIT);
                TrayRemove();
                DestroyWindow(hWnd);
            }
            return 0;
        }
        if (wParam == ANIM_TIMER_ID) {
            TickAnimation(hWnd);
            return 0;
        }
        if (wParam == TASK_TIMER_ID) {
            UpdateTaskThroughput();
            // 清单行数会随着文件完成而减少：这里同步窗口高度，避免列表上方空出一块
            const int rowsNow = VisibleTaskRows();
            if (rowsNow != g_taskRowsApplied) {
                g_taskRowsApplied = rowsNow;
                SetBusyLayout(g_progVisible);
            }
            InvalidateRect(hWnd, NULL, FALSE);
            return 0;
        }
        break;
    }

    default:
        return DefWindowProcW(hWnd, msg, wParam, lParam);
    }
    return 0;
}

// 进度条已自绘，配色随主题自动生效（原先的 ApplyProgressBarTheme 空实现已删除）

// 统一的消息提示入口：WinUI 3 风格 + 全局语言 + 提示音
static void ShowUiMessage(HWND owner, UiIcon icon, const std::wstring& caption,
                          const std::wstring& text, bool topmost) {
    UiMessage m;
    m.caption = caption;
    m.text = text;
    m.icon = icon;
    m.buttons = MB_OK;
    m.topmost = topmost;
    m.sound = true;
    UiShowMessage(owner, m);
}

static std::wstring FileNameOf(const std::wstring& p) {
    const size_t pos = p.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? p : p.substr(pos + 1);
}

static std::wstring DirOf(const std::wstring& p) {
    const size_t pos = p.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? std::wstring() : p.substr(0, pos + 1);
}

static std::wstring WithTrailingSlash(std::wstring dir) {
    if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') dir += L'\\';
    return dir;
}

// 根据设置计算某个文件的输出路径；askEveryTime 时通过 UI 线程弹保存对话框
static std::wstring ResolveOutputPath(const std::wstring& src, bool encrypting,
                                      OutDirMode mode, const std::wstring& fixedDir,
                                      bool& skipped) {
    skipped = false;
    const std::wstring base = FileNameOf(src);
    std::wstring target;
    if (encrypting) {
        target = base + L".enc";
    }
    else {
        target = (base.size() > 4 && base.substr(base.size() - 4) == L".enc")
                     ? base.substr(0, base.size() - 4) : base;
    }

    std::wstring dir;
    switch (mode) {
    case OutDirMode::FixedDir:
        dir = fixedDir.empty() ? DirOf(src) : WithTrailingSlash(fixedDir);
        break;
    case OutDirMode::SourceDir:
    case OutDirMode::AskEveryTime:
    default:
        dir = DirOf(src);
        break;
    }

    if (mode != OutDirMode::AskEveryTime) return dir + target;

    // 交给 UI 线程弹保存对话框
    AskOutputPath req;
    req.suggested = dir + target;
    req.done = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!req.done) { skipped = true; return std::wstring(); }

    if (!g_mainWnd || !PostMessageW(g_mainWnd, WM_APP_ASK_OUTPUT_PATH, 0,
                                    reinterpret_cast<LPARAM>(&req))) {
        CloseHandle(req.done);
        skipped = true;
        return std::wstring();
    }
    // 等待 UI 线程完成（超时视为取消，避免主窗口先销毁导致永久阻塞）
    const DWORD wr = WaitForSingleObject(req.done, 5 * 60 * 1000);
    CloseHandle(req.done);
    if (wr != WAIT_OBJECT_0 || req.cancelled) {
        skipped = true;
        return std::wstring();
    }
    return req.result;
}

// 批量逐个输入密码时，在密码框标题下方显示当前文件名（含 i/n 计数），
// 便于用户确认正在为哪个文件设置/输入密码。
static std::wstring PasswordSubtitle(const std::wstring& file, size_t index, size_t total) {
    if (total <= 1) return file;
    return file + L"    (" + std::to_wstring(index + 1) + L"/" + std::to_wstring(total) + L")";
}

// 加密前收集密码；allowProtection 为真时在密码框里显示防暴力破解设置区。
// 返回值即 uiProt 的内容，直接写进文件头。
// allowDecoy 为真时（仅单文件加密）密码框里会多出「使用诱饵文件（可否认加密）」。
// 勾选后依次让用户选诱饵文件、设假密码，两者都有效才写回 outDecoy*。
static bool CollectEncryptPassword(HWND owner, const std::wstring& subtitle,
                                   std::string& outPwd, Protection& outProt,
                                   bool allowProtection,
                                   bool allowDecoy,
                                   std::wstring* outDecoyFile,
                                   std::string* outDecoyPwd) {
    // 默认值：保护关闭；勾选后默认 3 次 / 永久删除 / 锁定 7 天
    UiProtection ui;
    ui.enabled = false;
    ui.maxTries = 3;
    ui.action = 0;
    ui.lockDays = 7;

    bool useDecoy = false;
    // 密码是随机生成时，关掉对话框前必须让用户确认「已保存」——
    // 点「返回」就重新打开设置密码界面，而不是直接开始加密。
    std::string prevPwd;      // 上一次生成/输入的密码，供「返回」后回填
    bool        prevGenerated = false;
    for (;;) {
        bool generated = false;
        if (!ShowPasswordDialog(owner, outPwd, true, subtitle, allowProtection, &ui,
                                -1, allowDecoy, &useDecoy, &generated,
                                prevPwd, prevGenerated))
            return false;

        if (!generated || outPwd.empty()) break;

        const std::wstring wpwd(outPwd.begin(), outPwd.end());
        UiMessage m;
        m.icon = UiIcon::Warning;
        m.caption = tr(L"请保存这个密码", L"Save this password");
        // tr() 只接受 const wchar_t*，所以先拼好再传 c_str()
        const std::wstring zhText =
            L"以下是为本次加密随机生成的密码，请立即妥善保存。\n"
            L"忘记密码将无法解密，且无法找回。";
        const std::wstring enText =
            L"This password was randomly generated for this encryption. "
            L"Store it safely now.\n"
            L"Without it the file cannot be decrypted, and it cannot be recovered.";
        m.text = tr(zhText.c_str(), enText.c_str());
        m.selectable = wpwd;    // 只读、可选中、可 Ctrl+C 复制
        m.buttons = MB_OKCANCEL;
        m.labels = { tr(L"我已保存", L"I saved it"), tr(L"返回", L"Back") };
        m.topmost = true;
        if (UiShowMessage(owner, m) == IDOK) break;
        // 取消：回到设置密码界面，并带上刚才那个密码（否则用户再也拿不到它）
        prevPwd = outPwd;
        prevGenerated = true;
    }

    outProt.enabled = ui.enabled;
    outProt.maxTries = ui.maxTries;
    outProt.action = (ui.action == 1) ? ProtectionAction::Lock : ProtectionAction::Delete;
    outProt.lockDays = ui.lockDays;

    if (allowDecoy && useDecoy && outDecoyFile && outDecoyPwd) {
        const std::wstring decoy = OpenFileDialog(false);
        if (decoy.empty()) return false;   // 用户取消了诱饵文件选择

        std::string fake;
        if (!ShowPasswordDialog(owner, fake, true,
                                tr(L"设置假密码：被胁迫时交出的就是它",
                                   L"Set the decoy password (the one you hand over)"),
                                false, nullptr))
            return false;
        if (fake.empty()) {
            ShowUiMessage(owner, UiIcon::Error, tr(L"无法使用诱饵", L"Decoy unavailable"),
                          tr(L"假密码不能为空。", L"The decoy password cannot be empty."), true);
            return false;
        }
        if (fake == outPwd) {
            ShowUiMessage(owner, UiIcon::Error, tr(L"无法使用诱饵", L"Decoy unavailable"),
                          tr(L"假密码不能与真密码相同，否则诱饵没有意义。",
                             L"The decoy password must differ from the real one."), true);
            return false;
        }
        *outDecoyFile = decoy;
        *outDecoyPwd = fake;
    }
    return true;
}

// 解密前收集密码。受保护文件：
//   * 锁定期内直接拒绝（即使密码正确）
//   * 锁定到期则把剩余次数重置为初始值
//   * 密码错误 -> 扣减 -> 带着新的剩余次数重新弹框，直到用尽或用对
static PwdCollect CollectDecryptPassword(HWND owner, const std::wstring& file,
                                         std::string& outPwd, std::wstring& blockedMsg) {
    FileProtState st;
    const bool haveState = FileEncryptor::ReadProtState(file, st);

    if (haveState && st.isProtected) {
        if (st.lockUntil != 0) {
            const uint64_t now = FileEncryptor::NowUnix();
            if (now < st.lockUntil) {
                blockedMsg = tr(L"该文件已被锁定，剩余 ", L"This file is locked for another ")
                           + FormatDuration(st.lockUntil - now);
                return PwdCollect::Blocked;
            }
            // 锁定已到期：恢复次数并清除锁定时间
            FileEncryptor::WriteMutableState(file, st.maxTries, 0);
            st.remaining = st.maxTries;
            st.lockUntil = 0;
        }

        for (;;) {
            std::string pwd;
            if (!ShowPasswordDialog(owner, pwd, false, file, false, nullptr, st.remaining))
                return PwdCollect::Cancelled;

            FileProtState cur = st;
            const ProtVerify vr = FileEncryptor::VerifyPassword(file, pwd, cur);
            if (vr != ProtVerify::Wrong) {   // Ok 或无法快速校验都交给后续解密判断
                outPwd = pwd;
                return PwdCollect::Ok;
            }

            std::wstring msg;
            const int left = FileEncryptor::ConsumeAttempt(file, cur, msg);
            if (left <= 0) {
                blockedMsg = msg;
                return PwdCollect::Blocked;
            }
            st.remaining = left;   // 带着新的剩余次数重新弹框
        }
    }

    if (!ShowPasswordDialog(owner, outPwd, false, file))
        return PwdCollect::Cancelled;
    return PwdCollect::Ok;
}

// ==================== 「安全删除」任务 ====================
//
// 与加解密共用同一个任务队列，所以批量处理、进度条、后台托盘、
// 「已完成 x / y」队列计数全部自动具备，不需要另写一套。
// UTF-8 -> UTF-16（用于把异常里的英文原因显示到中文界面）
static std::wstring Utf8ToWideStr(const std::string& s) {
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), NULL, 0);
    if (n <= 0) return std::wstring();
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

static void RunSecureDeleteTask(const std::vector<std::wstring>& files, int passes,
                                const std::vector<std::wstring>& dirsToRemove = {}) {
    const bool english   = g_langEnglish;
    // 显式点「安全删除」时至少要覆写一遍：0 在设置里表示"不删除"，
    // 用在这里会让按钮名不副实。总工作量与实际写入必须用同一个值。
    const int  usePasses = (passes > 0) ? passes : 1;

    auto postFileName = [](const std::wstring& path) {
        // 整条路径都发给 UI 线程：界面只显示文件名（超长用省略号），
        // 完整路径留给 tooltip，这样同名文件也能分辨。
        wchar_t* buf = new wchar_t[path.size() + 1];
        wcscpy_s(buf, path.size() + 1, path.c_str());
        PostMessageW(g_mainWnd, WM_APP_SET_FILE, 0, (LPARAM)buf);
    };
    auto postMessage = [](UiIcon icon, const std::wstring& caption,
                          const std::wstring& text, bool topmost) {
        UiMessagePayload* payload = new UiMessagePayload();
        payload->icon = icon;
        payload->caption = caption;
        payload->text = text;
        payload->topmost = topmost;
        PostMessageW(g_mainWnd, WM_APP_SHOW_MESSAGE, 0, (LPARAM)payload);
    };

    // 先把每个文件的工作量算出来：进度必须走完整的"开始文件 / 结束文件"生命周期，
    // 否则 g_progDoneBytes 永远不推进 —— 表现为删完一个卡在 100%，
    // 下一个又从 0% 开始（因为没有 ProgressEndFile 把它计入已完成）。
    std::vector<uint64_t> perFileBytes;
    perFileBytes.reserve(files.size());
    uint64_t total = 0;
    const ULONGLONG taskStartTick = GetTickCount64();   // 用于实测吞吐（估算预计时长）
    for (const auto& f : files) {
        uint64_t sz = 0;
        // 用 GetFileAttributesEx 取大小：不需要读权限，
        // 这样"不可读"的文件也能算出正确的工作量（否则总量算 0，进度会一直卡在 0%）
        WIN32_FILE_ATTRIBUTE_DATA ad = {};
        if (GetFileAttributesExW(f.c_str(), GetFileExInfoStandard, &ad)) {
            sz = ((uint64_t)ad.nFileSizeHigh << 32) | ad.nFileSizeLow;
        }
        // 工作量 = 文件大小 × 覆写次数（与 fe::SecureDeleteFile 上报的字节口径一致）
        perFileBytes.push_back(sz * (uint64_t)usePasses);
        total += perFileBytes.back();
    }
    ProgressReset(total);
    PostMessageW(g_mainWnd, WM_APP_SHOW_PROGRESS, 1, 0);

    int okCount = 0;
    std::wstring failedList;
    for (int idx = NextFileIndex(); idx >= 0; idx = NextFileIndex()) {
        g_runningFileIndex = idx;
        const std::wstring& f = files[(size_t)idx];
        ProgressBeginFile(perFileBytes[(size_t)idx]);   // 缺了这句 g_progFileTotal 就是 0
        postFileName(f);
        try {
            // 本地包装已把 fe:: 上报的累计字节转成增量，所以这里用 ProgressAdd
            SecureDeleteFile(f, usePasses, [](uint64_t n) { ProgressAdd(n); });
            ++okCount;
        }
        catch (const TaskCancelled&) {
            // 正在覆写的这一个被放弃：已覆写的部分不回滚，跳过它继续下一个
            ProgressEndFile();
            g_cancelCurrent = 0;
            continue;
        }
        catch (const std::exception& e) {
            // 把失败原因一并列出，否则用户只看到"失败"不知道为什么
            failedList += f + L"\n    " + Utf8ToWideStr(std::string(e.what())) + L"\n";
        }
        ProgressEndFile();   // 缺了这句进度永远不跨文件累加
    }

    g_runningFileIndex = -1;
    EndFileOrder();
    // 收尾：对齐到 100% 并隐藏进度条（加解密路径也是这么做的）。
    // 少了它进度条会一直停在 100% 不消失。
    ProgressFinish();

    // 删除文件夹：里面的文件已经删完，现在把（应该已经空的）目录移除。
    // 按路径长度从长到短，保证先删子目录再删父目录。
    if (!dirsToRemove.empty()) {
        std::vector<std::wstring> dirs = dirsToRemove;
        std::sort(dirs.begin(), dirs.end(),
                  [](const std::wstring& a, const std::wstring& b) { return a.size() > b.size(); });
        for (const auto& d : dirs) {
            // RemoveDirectoryW 只能删空目录；非空说明里面有删不掉的东西，忽略即可
            RemoveDirectoryW(d.c_str());
        }
    }

    // 用本批的实测吞吐更新设置里的估算值（指数平滑，避免单次抖动）。
    // 这样"预计耗时"会随着使用越来越贴近真机表现。
    {
        const ULONGLONG elapsed = GetTickCount64() - taskStartTick;
        const uint64_t written = total * (uint64_t)usePasses;
        if (elapsed > 200 && written > 0) {
            uint64_t measured = written / 1024ULL * 1000ULL / (uint64_t)elapsed;   // KB/s
            if (measured < 1024) measured = 1024;
            if (measured > 8ULL * 1024 * 1024) measured = 8ULL * 1024 * 1024;
            const int oldV = (Settings().delKBps > 0) ? Settings().delKBps : 256000;
            const int newV = (int)(((int64_t)oldV * 3 + (int64_t)measured) / 4);
            if (Settings().delKBps != newV) {
                Settings().delKBps = newV;
                SettingsSave();
            }
        }
    }

    if (failedList.empty()) {
        const std::wstring text = english
            ? (L"Securely deleted " + std::to_wstring(okCount) + L" file(s).")
            : (L"已安全删除 " + std::to_wstring(okCount) + L" 个文件。");
        postMessage(UiIcon::Info, english ? L"Done" : L"完成", text, true);
    }
    else {
        const std::wstring text =
            (english ? L"The following files could not be deleted:\n\n"
                     : L"以下文件删除失败：\n\n") + failedList;
        postMessage(UiIcon::Error, english ? L"Failed" : L"失败", text, true);
    }
}

// 把任务放进队列，并在没有 worker 时启动一个。
// 加解密与安全删除共用它 —— 这是三者（批量 / 进度条 / 后台托盘）行为一致的保证。
static void EnqueueAndRun(TaskRequest task);

// 加解密任务
static void StartProcessing(std::vector<std::wstring> files,
                            std::vector<std::string> perFilePasswords,
                            std::string singlePassword,
                            std::vector<Protection> perFileProts,
                            Protection singleProt,
                            std::wstring decoyFile,
                            std::string  decoyPwd) {
    if (files.empty()) return;

    TaskRequest task;
    task.files = std::move(files);
    task.perFilePasswords = std::move(perFilePasswords);
    task.singlePassword = std::move(singlePassword);
    task.perFileProts = std::move(perFileProts);
    task.singleProt = singleProt;
    task.decoyFile = std::move(decoyFile);
    task.decoyPwd = std::move(decoyPwd);
    EnqueueAndRun(std::move(task));
}

// 安全删除任务：只需文件列表 + 覆写次数
static void StartSecureDelete(std::vector<std::wstring> files, int passes,
                              std::vector<std::wstring> dirsToRemove = {}) {
    if (files.empty() && dirsToRemove.empty()) return;
    TaskRequest task;
    task.files = std::move(files);
    task.isSecureDelete = true;
    task.deletePasses = passes;
    task.dirsToRemove = std::move(dirsToRemove);
    EnqueueAndRun(std::move(task));
}

// 把秒数写成「约 X」这种自然语言（中英各一套）
static std::wstring FormatEta(uint64_t secs) {
    if (secs < 1) secs = 1;
    wchar_t buf[128] = {};
    if (secs < 60) {
        // tr() 只收 const wchar_t*，这里直接格式化
        if (g_langEnglish) swprintf_s(buf, L"about %llu s", secs);
        else               swprintf_s(buf, L"约 %llu 秒", secs);
        return buf;
    }
    if (secs < 3600) {
        const uint64_t m = secs / 60, s = secs % 60;
        if (g_langEnglish) {
            swprintf_s(buf, L"about %llu min %llu s", m, s);
        }
        else {
            swprintf_s(buf, L"约 %llu 分 %llu 秒", m, s);
        }
        return buf;
    }
    const uint64_t h = secs / 3600, m = (secs % 3600) / 60;
    if (g_langEnglish) swprintf_s(buf, L"about %llu h %llu min", h, m);
    else               swprintf_s(buf, L"约 %llu 小时 %llu 分", h, m);
    return buf;
}

// 安全删除的预计时长：总写入量 / 实测吞吐 + 每个文件的固定开销
static uint64_t EstimateDeleteSeconds(const std::vector<std::wstring>& files, int passes) {
    uint64_t totalBytes = 0;
    for (const auto& f : files) {
        WIN32_FILE_ATTRIBUTE_DATA ad = {};
        if (GetFileAttributesExW(f.c_str(), GetFileExInfoStandard, &ad)) {
            totalBytes += ((uint64_t)ad.nFileSizeHigh << 32) | ad.nFileSizeLow;
        }
    }
    const uint64_t work = totalBytes * (uint64_t)(passes > 0 ? passes : 1);
    const uint64_t kbps = (uint64_t)((Settings().delKBps > 0) ? Settings().delKBps : 256000);
    uint64_t secs = work / (kbps * 1024ULL);
    if (work > 0 && secs == 0) secs = 1;      // 有数据就别显示 0
    // 每个文件每遍还有打开/刷盘/删除的固定开销，按 20ms 估
    secs += (uint64_t)files.size() * (uint64_t)(passes > 0 ? passes : 1) * 20ULL / 1000ULL;
    return secs;
}

// 安全删除前的二次确认。
// 删除不可撤销，无论从按钮还是拖放进来都必须先过这一关。
static void ConfirmAndSecureDelete(HWND owner, std::vector<std::wstring> paths) {
    if (paths.empty()) return;

    // 传进来的可能是文件夹。展开成里面的文件，同时记下文件夹本身 ——
    // 删完文件后要把它也移除，否则会留下一堆空目录。
    std::vector<std::wstring> files;
    std::vector<std::wstring> dirs;
    for (const auto& p : paths) {
        const DWORD attrs = GetFileAttributesW(p.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            CollectDirsRecursive(p, dirs);   // 含所有子目录，删完文件后自底向上移除
            CollectFilesRecursive(p, files);
        }
        else {
            files.push_back(p);
        }
    }
    if (files.empty() && dirs.empty()) return;

    const bool english = g_langEnglish;
    // 显式删除至少覆写一遍（设置里的 0 表示"加密后不删源文件"，用在这里没有意义）
    const int configured = (int)Settings().secureDelete;
    const int passes = (configured > 0) ? configured : 1;

    // 预计时长：用之前实测的吞吐估算，写进确认框让用户有心理准备
    std::wstring etaNote;
    {
        const uint64_t secs = EstimateDeleteSeconds(files, passes);
        if (secs > 0) {
            etaNote = g_langEnglish
                ? (L"\n\nEstimated time: " + FormatEta(secs) + L".")
                : (L"\n\n预计耗时：" + FormatEta(secs) + L"。");
        }
    }

    // 文件夹信息：让用户清楚这一下会把整个目录都删掉
    std::wstring dirNote;
    if (!dirs.empty()) {
        if (files.empty()) {
            dirNote = english
                ? (L"\n\n" + std::to_wstring(dirs.size()) + L" folder(s) will be removed.")
                : (L"\n\n将一并移除 " + std::to_wstring(dirs.size()) + L" 个文件夹（含其中所有文件）。");
        }
        else {
            dirNote = english
                ? (L"\n\n" + std::to_wstring(dirs.size()) + L" folder(s) will be removed as well.")
                : (L"\n\n将一并移除 " + std::to_wstring(dirs.size()) + L" 个文件夹（含其中所有文件）。");
        }
    }

    std::wstring text;
    if (files.size() == 1 && dirs.empty()) {
        const size_t pos = files[0].find_last_of(L"\\/");
        const std::wstring name = (pos == std::wstring::npos) ? files[0] : files[0].substr(pos + 1);
        text = english
            ? (L"Securely delete this file?\n\n" + name +
               L"\n\nIt will be overwritten " + std::to_wstring(passes) +
               L" time(s) and then deleted. This cannot be undone.")
            : (L"确定要安全删除这个文件吗？\n\n" + name +
               L"\n\n将覆写 " + std::to_wstring(passes) +
               L" 次后删除，此操作不可恢复。");
    }
    else {
        text = english
            ? (L"Securely delete these " + std::to_wstring(files.size()) +
               L" files?\n\nEach will be overwritten " + std::to_wstring(passes) +
               L" time(s) and then deleted. This cannot be undone.")
            : (L"确定要安全删除这 " + std::to_wstring(files.size()) +
               L" 个文件吗？\n\n每个将覆写 " + std::to_wstring(passes) +
               L" 次后删除，此操作不可恢复。");
        text += dirNote;
    }
    text += etaNote;

    UiMessage m;
    m.icon = UiIcon::Warning;
    m.caption = english ? L"Confirm secure delete" : L"确认安全删除";
    m.text = text;
    m.buttons = MB_YESNO;
    m.topmost = true;
    if (UiShowMessage(owner, m) != IDYES) return;

    StartSecureDelete(std::move(files), passes, std::move(dirs));
}

// 任务清单里显示的名字：单文件给文件名，多文件给"N 个文件"
static std::wstring TaskLabelOf(const TaskRequest& t) {
    if (t.files.size() == 1) return FileNameOf(t.files[0]);
    return std::to_wstring(t.files.size()) + tr(L" 个文件", L" files");
}

static void EnqueueAndRun(TaskRequest task) {
    // 任务清单需要的展示信息在这里补齐（入队时文件列表已经定下来了）
    task.meta.id        = g_taskSeq.fetch_add(1);
    task.meta.fileCount = (int)task.files.size();
    task.meta.label     = TaskLabelOf(task);
    task.meta.kind      = task.isSecureDelete
                              ? TaskKind::SecureDelete
                              : (task.files.empty()
                                     ? TaskKind::Encrypt
                                     : (task.files[0].size() >= 4 &&
                                        task.files[0].substr(task.files[0].size() - 4) == L".enc"
                                            ? TaskKind::Decrypt
                                            : TaskKind::Encrypt));
    {
        task.meta.files = task.files;
        task.meta.fileBytes.clear();
        task.meta.fileBytes.reserve(task.files.size());
        uint64_t bytes = 0;
        for (const auto& f : task.files) {
            const uint64_t sz = FileSizeOfPath(f);
            task.meta.fileBytes.push_back(sz * (uint64_t)(1 + task.deletePasses));
            bytes += sz;
        }
        task.meta.passes = task.isSecureDelete ? (1 + task.deletePasses) : 1;
        task.meta.bytes = bytes * (uint64_t)(1 + task.deletePasses);
    }

    // 入队。已有 worker 在跑时**不再报错**，交给它按顺序处理后续任务。
    bool needStart = false;
    {
        // 入队与「由谁负责跑」的判定必须在同一把锁内。
        // 否则会出现竞态：worker 刚判空准备收工，任务刚好入队，
        // 于是新任务以为"已有 worker 会处理"，而 worker 已经退出 —— 任务永远不执行。
        std::lock_guard<std::mutex> lk(g_queueMutex);
        g_taskQueue.push_back(std::move(task));
        if (!g_workerRunning.exchange(true)) needStart = true;
    }
    if (g_mainWnd) PostMessageW(g_mainWnd, WM_APP_QUEUE_CHANGED, 0, 0);
    if (!needStart) return;   // 已有 worker：它会接着取队列

    std::thread worker([]() {
      for (;;) {
        TaskRequest req;
        {
            std::lock_guard<std::mutex> lk(g_queueMutex);
            if (g_taskQueue.empty()) {
                // 判空与清除运行标志同锁，杜绝上述竞态
                g_workerRunning = false;
                g_tasksDone = 0;    // 一批任务全部结束，计数清零
                break;
            }
            req = std::move(g_taskQueue.front());
            g_taskQueue.pop_front();
        }
        g_taskRunning = 1;   // 开始执行：总数里要算上它
        g_cancelCurrent = 0; // 新任务从"未取消"开始
        {
            std::lock_guard<std::mutex> lk(g_queueMutex);
            g_runningMeta      = req.meta;
            g_runningMetaValid = true;
        }
        g_runningFileIndex = -1;
        BeginFileOrder(req.meta.id, req.files.size());

        std::vector<std::wstring> files            = std::move(req.files);
        const bool                isSecureDelete   = req.isSecureDelete;
        const int                 reqDeletePasses  = req.deletePasses;
        const std::vector<std::wstring> reqDirs    = std::move(req.dirsToRemove);
        std::vector<std::string>  perFilePasswords = std::move(req.perFilePasswords);
        const std::string         singlePassword   = std::move(req.singlePassword);
        std::vector<Protection>   perFileProts     = std::move(req.perFileProts);
        const Protection          singleProt       = req.singleProt;
        const std::wstring        decoyFile        = std::move(req.decoyFile);
        const std::string         decoyPwd         = std::move(req.decoyPwd);

        // ---- 「安全删除」任务：与加解密完全分开的一条路径 ----
        if (isSecureDelete) {
            try {
                RunSecureDeleteTask(files, reqDeletePasses, reqDirs);
            }
            catch (const TaskCancelled&) {
                // 已覆写的部分不再回滚（覆写本身是覆盖写，原内容已经没了），
                // 只是停下来、不再继续处理后面的文件。
            }
            {
                std::lock_guard<std::mutex> lk(g_queueMutex);
                g_runningMetaValid = false;
            }
            g_cancelCurrent = 0;
            g_taskRunning = 0;
            g_tasksDone++;
            if (g_mainWnd) PostMessageW(g_mainWnd, WM_APP_QUEUE_CHANGED, 0, 0);
            continue;
        }

        // 设置快照在每个任务开始时重读 —— 所以设置改动对“下一个任务”生效，
        // 语言与主题则由设置对话框立即应用。
        const AppSettings& cfg = Settings();
        const int iterations = StrengthIterations(cfg.strength);
        const int deletePasses = (int)cfg.secureDelete;
        const bool keepSource = cfg.keepSource;   // 独立的「保留源文件」开关
        const OutDirMode outMode = cfg.outDir;
        const std::wstring fixedDir = cfg.fixedOutDir;

        const bool english = g_langEnglish;

        // 统计所有输入文件的总字节数，用于跨文件的整体进度。
        // 加密后如果还要覆写删除源文件，那部分耗时同样计入总工作量——
        // 否则大文件会在进度条到 100% 后长时间“卡住”（其实是在覆写）。
        const bool encryptingTask = !(files.empty() ||
            (files[0].size() >= 4 && files[0].substr(files[0].size() - 4) == L".enc"));
        const uint64_t deleteMultiplier =
            (encryptingTask && !keepSource && deletePasses > 0) ? (uint64_t)deletePasses : 0;

        uint64_t totalBytes = 0;
        for (const auto& f : files) {
            HANDLE h = CreateFileW(f.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
            if (h != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER li = {};
                if (GetFileSizeEx(h, &li) && li.QuadPart > 0)
                    totalBytes += (uint64_t)li.QuadPart * (1 + deleteMultiplier);
                CloseHandle(h);
            }
        }

        ProgressReset(totalBytes);
        ShowProgressBar(true);   // 所有文件都显示进度条（不再按大小判断）
        std::vector<std::wstring> failures;
        size_t processed = 0;

        // 进度条上方显示的文件名：整条路径发给 UI 线程（界面截成文件名 + tooltip 用完整路径）
        auto postFileName = [](const std::wstring& path) {
            wchar_t* buf = new wchar_t[path.size() + 1];
            wcscpy_s(buf, path.size() + 1, path.c_str());
            PostMessageW(g_mainWnd, WM_APP_SET_FILE, 0, (LPARAM)buf);
        };
        auto postMessage = [](UiIcon icon, const std::wstring& caption,
                              const std::wstring& text, bool topmost) {
            UiMessagePayload* payload = new UiMessagePayload();
            payload->icon = icon;
            payload->caption = caption;
            payload->text = text;
            payload->topmost = topmost;
            PostMessageW(g_mainWnd, WM_APP_SHOW_MESSAGE, 0, (LPARAM)payload);
        };

        for (int idx = NextFileIndex(); idx >= 0; idx = NextFileIndex()) {
            const std::wstring& f = files[(size_t)idx];
            const bool isEnc = (f.size() >= 4 && f.substr(f.size() - 4) == L".enc");
            g_runningFileIndex = idx;

            // 进度条上方只显示文件名（超长省略号 + tooltip 显示完整路径），
            // 整体进度由下方“已完成 x / y”体现
            postFileName(f);

            std::string usePwd;
            if (!perFilePasswords.empty()) {
                if (idx < perFilePasswords.size()) usePwd = perFilePasswords[idx];
            }
            else {
                usePwd = singlePassword;
            }

            bool skipped = false;
            const std::wstring out_path = ResolveOutputPath(f, !isEnc, outMode, fixedDir, skipped);
            if (skipped) continue;   // 用户取消了这一个文件的保存对话框

            // 当前文件的原始大小：用于把覆写删除的工作量也计入进度
            uint64_t fileBytes = 0;
            {
                HANDLE hs = CreateFileW(f.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
                if (hs != INVALID_HANDLE_VALUE) {
                    LARGE_INTEGER li = {};
                    if (GetFileSizeEx(hs, &li) && li.QuadPart > 0) fileBytes = (uint64_t)li.QuadPart;
                    CloseHandle(hs);
                }
            }

            try {
                if (isEnc) {
                    FileEncryptor::decryptFileTo(f, out_path, usePwd);
                    // 加密文件本身是密文，不含明文残留，无需覆写；
                    // “禁用”= 保留不删，其余档位直接删除。
                    if (!keepSource) SecureDeleteFile(f, 0);
                }
                else {
                    // 每个文件可以有自己的防暴力破解策略（批量逐个设置密码时）
                    Protection prot = singleProt;
                    if (!perFileProts.empty() && idx < perFileProts.size())
                        prot = perFileProts[idx];
                    // 诱饵只在单文件任务里收集，批量时 decoyFile 为空
                    // 设置里勾了「禁用诱饵文件」时只写一个槽，体积回到约 1 倍
                    const bool singleSlot = Settings().decoyDisabled;
                    FileEncryptor::encryptFileTo(f, out_path, usePwd, iterations, prot,
                                                 singleSlot ? std::wstring() : decoyFile,
                                                 singleSlot ? std::string() : decoyPwd,
                                                 singleSlot);
                    // 源文件含明文，按设置覆写 N 次后删除；“禁用”= 保留不删。
                    // 覆写大文件很耗时，必须上报进度并切换阶段文案，
                    // 否则进度条会一直停在 100% 让人以为卡死。
                    if (!keepSource) {
                        if (deletePasses > 0) {
                            ProgressBeginFile(fileBytes * (uint64_t)deletePasses);
                            SecureDeleteFile(f, deletePasses, [](uint64_t n) { ProgressAdd(n); });
                            ProgressEndFile();
                        }
                        else {
                            SecureDeleteFile(f, 0);
                        }
                    }
                }
                ++processed;
            }
            catch (const TaskCancelled&) {
                // 放弃当前文件：删掉没写完的输出（加密是直接写最终 .enc 的），
                // 源文件在成功产出后才删，所以这里源文件天然是完整的。
                // 只跳过这一个文件，队列里剩下的继续处理。
                DeleteFileW(out_path.c_str());
                g_cancelCurrent = 0;
                continue;
            }
            catch (const std::exception& e) {
                const std::wstring werr = narrow_to_wstring(e.what());
                std::wstring extra;

                // 批量「使用相同密码」时，只有第一个受保护文件在收集阶段校验过；
                // 其余文件如果实际解密失败（认证失败），就在这里各自扣减次数。
                // 这是有意的取舍：避免为 N 个文件逐个弹框，同时次数仍然会被记上。
                if (isEnc && werr.find(L"认证失败") != std::wstring::npos) {
                    FileProtState pst;
                    if (FileEncryptor::ReadProtState(f, pst) && pst.isProtected) {
                        std::wstring msg;
                        FileEncryptor::ConsumeAttempt(f, pst, msg);
                        if (!msg.empty()) extra = L"\n" + msg;
                    }
                }
                failures.push_back(f + L"\n" + werr + extra);
            }
        }

        g_runningFileIndex = -1;
        EndFileOrder();
        ProgressFinish();

        {
            std::lock_guard<std::mutex> lk(g_queueMutex);
            g_runningMetaValid = false;
        }
        g_cancelCurrent = 0;
        g_taskRunning = 0;
        g_tasksDone++;
        if (g_mainWnd) PostMessageW(g_mainWnd, WM_APP_QUEUE_CHANGED, 0, 0);
        {
            // 重新在锁内确认一次：任务执行期间可能又有新任务入队
            std::lock_guard<std::mutex> lk(g_queueMutex);
            if (!g_taskQueue.empty()) continue;   // 还有排队任务：跳过“完成后行为”
        }

        if (!failures.empty()) {
            std::wstring body;
            for (size_t i = 0; i < failures.size(); ++i) {
                if (i) body += L"\n\n";
                body += failures[i];
            }
            postMessage(UiIcon::Error,
                        english ? L"Failed" : L"失败",
                        (english ? L"Failed to process the following file(s):\n\n"
                                 : L"以下文件处理失败：\n\n") + body,
                        true);
        }
        else if (processed == 0) {
            // 全部被跳过（用户逐个取消了保存对话框）
        }
        else {
            const bool encryptOp = files.empty() ||
                !(files[0].size() >= 4 && files[0].substr(files[0].size() - 4) == L".enc");
            std::wstring text;
            if (files.size() == 1) {
                if (encryptOp) {
                    text = keepSource ? tr(L"加密成功。", L"Encryption succeeded.")
                                      : tr(L"加密成功，源文件已删除。", L"Encryption succeeded, the source file was deleted.");
                }
                else {
                    text = keepSource ? tr(L"解密成功。", L"Decryption succeeded.")
                                      : tr(L"解密成功，加密文件已删除。", L"Decryption succeeded, the encrypted file was deleted.");
                }
            }
            else {
                text = (encryptOp ? tr(L"加密完成，共 ", L"Encryption completed for ")
                                  : tr(L"解密完成，共 ", L"Decryption completed for "))
                    + std::to_wstring(files.size())
                    + tr(L" 个文件。", L" file(s).");
                if (!keepSource) {
                    text += encryptOp ? tr(L"源文件已删除。", L" Source files were deleted.")
                                      : tr(L"加密文件已删除。", L" Encrypted files were deleted.");
                }
            }
            postMessage(UiIcon::Info, english ? L"Success" : L"成功", text, true);
        }

      }   // for (;;) 任务队列循环（g_workerRunning 已在锁内清除）

      // 用户之前选择“后台运行”：任务结束后自动退出（进度条已关闭，这里再关窗口）
      if (g_runInBackground && g_mainWnd) {
          PostMessageW(g_mainWnd, WM_APP_BACKGROUND_DONE, 0, 0);
      }
    });
    worker.detach();
}

// 设置对话框：打开、回填、保存并让改动立即生效
static void ShowSettingsDialog(HWND owner) {
    const AppSettings& s = Settings();
    UiSettingsData d;
    d.language     = (int)s.language;
    d.theme        = (int)s.theme;
    d.outDir       = (int)s.outDir;
    d.fixedDir     = s.fixedOutDir;
    d.secureDelete = (int)s.secureDelete;

    d.strength     = (int)s.strength;
    d.decoyDisabled = s.decoyDisabled ? 1 : 0;
    d.keepSource   = s.keepSource ? 1 : 0;
    // 随机密码生成器
    d.pwGenLength  = s.pwGenLength;
    d.pwGenUpper   = s.pwGenUpper   ? 1 : 0;
    d.pwGenLower   = s.pwGenLower   ? 1 : 0;
    d.pwGenDigits  = s.pwGenDigits  ? 1 : 0;
    d.pwGenSymbols = s.pwGenSymbols ? 1 : 0;
    d.shellMenu    = s.shellMenu ? 1 : 0;

    if (!UiShowSettings(owner, d)) return;

    AppSettings& w = Settings();
    w.language     = (LangMode)d.language;
    w.theme        = (ThemeMode)d.theme;
    w.outDir       = (OutDirMode)d.outDir;
    w.fixedOutDir  = d.fixedDir;
    w.secureDelete = d.secureDelete;

    w.strength     = (StrengthMode)d.strength;
    w.decoyDisabled = (d.decoyDisabled != 0);
    w.keepSource = (d.keepSource != 0);
    w.pwGenLength  = d.pwGenLength;
    w.pwGenUpper   = (d.pwGenUpper   != 0);
    w.pwGenLower   = (d.pwGenLower   != 0);
    w.pwGenDigits  = (d.pwGenDigits  != 0);
    w.pwGenSymbols = (d.pwGenSymbols != 0);
    w.shellMenu  = (d.shellMenu != 0);
    SettingsSave();

    // 右键菜单开关立即生效（勾选就注册、取消就删除）
    ApplyShellMenuSetting();

    // 立即生效：语言 + 主题
    g_langEnglish = LangIsEnglish(w.language);
    UpdateLanguageUI();
    ApplyMainWindowWidth();
    UiSetThemeOverride((int)w.theme);
    if (g_mainWnd) UiApplyFrame(g_mainWnd, true, UiIsDark());
    // 四颗自绘按钮一起重绘：之前漏了「安全删除」，切完主题它会残留旧配色
    InvalidateMainControls();
}

// “每次都询问”输出位置时，工作线程请求 UI 线程弹一次保存对话框
static LRESULT HandleAskOutputPath(HWND hWnd, LPARAM lParam) {
    AskOutputPath* req = reinterpret_cast<AskOutputPath*>(lParam);
    if (req) {
        const std::wstring picked = SaveFileDialog(req->suggested);
        req->cancelled = picked.empty();
        req->result = picked;
        if (req->done) SetEvent(req->done);
    }
    (void)hWnd;
    return 0;
}

// ---------- 主入口：使用 WinMain (纯 GUI 应用，不创建控制台) ----------
// ==================== 资源管理器右键菜单支持 ====================
//
// 右键菜单用 MultiSelectModel=Player：Explorer 会**每个选中的文件启动一个进程**。
// 所以必须做单实例 —— 第一个进程建窗口，后面的把自己的文件清单转发过去再退出。
// 这样批量、进度条、后台托盘、队列计数全都自然复用，不需要另写一套。
//
// 菜单由 HKCU\Software\Classes\*\shell 注册（不需要管理员权限）。

// 解析命令行：FileEncryptor.exe --encrypt|--secure-delete <文件...>
static LaunchRequest ParseLaunchArgs() {
    LaunchRequest req;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return req;
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--encrypt")            req.kind = LaunchKind::Encrypt;
        else if (a == L"--secure-delete") req.kind = LaunchKind::SecureDelete;
        else if (a == L"--decrypt")       req.kind = LaunchKind::Decrypt;
        else if (!a.empty() && a[0] != L'-') req.files.push_back(a);
    }
    LocalFree(argv);
    return req;
}

// 打包成 WM_COPYDATA 用的扁平缓冲：[int kind][int count][路径\0][路径\0]...
static std::vector<BYTE> PackLaunch(const LaunchRequest& r) {
    std::vector<BYTE> buf;
    const int kind = (int)r.kind;
    const int count = (int)r.files.size();
    const BYTE* k = (const BYTE*)&kind;
    const BYTE* c = (const BYTE*)&count;
    buf.insert(buf.end(), k, k + sizeof(kind));
    buf.insert(buf.end(), c, c + sizeof(count));
    for (const auto& f : r.files) {
        const BYTE* p = (const BYTE*)f.c_str();
        buf.insert(buf.end(), p, p + (f.size() + 1) * sizeof(wchar_t));
    }
    return buf;
}

static bool UnpackLaunch(const BYTE* data, DWORD size, LaunchRequest& out) {
    if (!data || size < sizeof(int) * 2) return false;
    int kind = 0, count = 0;
    memcpy(&kind, data, sizeof(kind));
    memcpy(&count, data + sizeof(int), sizeof(count));
    out.kind = (LaunchKind)kind;
    out.files.clear();

    size_t off = sizeof(int) * 2;
    for (int i = 0; i < count && off + sizeof(wchar_t) <= size; ++i) {
        const wchar_t* s = (const wchar_t*)(data + off);
        const size_t maxChars = (size - off) / sizeof(wchar_t);
        size_t len = 0;
        while (len < maxChars && s[len]) ++len;
        out.files.push_back(std::wstring(s, len));
        off += (len + 1) * sizeof(wchar_t);
    }
    return true;
}

// 注册 / 更新右键菜单（幂等；每次启动都跑一遍，
// 这样即使 exe 被移动过，菜单里的路径也会自动纠正）
static void RegisterShellMenu() {
    wchar_t exe[MAX_PATH * 2] = {};
    if (!GetModuleFileNameW(NULL, exe, _countof(exe))) return;

    struct Verb { const wchar_t* key; const wchar_t* zh; const wchar_t* en; const wchar_t* arg; };
    const Verb verbs[] = {
        { L"FileEncryptor.Encrypt",      L"用FileEncryptor加密",     L"Encrypt with FileEncryptor",      L"--encrypt" },
        { L"FileEncryptor.SecureDelete", L"用FileEncryptor安全删除", L"Securely delete with FileEncryptor", L"--secure-delete" },
    };

    const bool english = (Settings().language == LangMode::English);
    for (const Verb& v : verbs) {
        const std::wstring base = std::wstring(L"Software\\Classes\\*\\shell\\") + v.key;

        HKEY hk = NULL;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, base.c_str(), 0, NULL, 0,
                            KEY_WRITE, NULL, &hk, NULL) == ERROR_SUCCESS) {
            const wchar_t* title = english ? v.en : v.zh;
            RegSetValueExW(hk, NULL, 0, REG_SZ, (const BYTE*)title,
                           (DWORD)((wcslen(title) + 1) * sizeof(wchar_t)));
            // 图标
            const std::wstring icon = std::wstring(exe) + L",0";
            RegSetValueExW(hk, L"Icon", 0, REG_SZ, (const BYTE*)icon.c_str(),
                           (DWORD)((icon.size() + 1) * sizeof(wchar_t)));
            // Player：每个文件单独启动一次进程（不限制数量），靠单实例转发汇总
            const wchar_t* model = L"Player";
            RegSetValueExW(hk, L"MultiSelectModel", 0, REG_SZ, (const BYTE*)model,
                           (DWORD)((wcslen(model) + 1) * sizeof(wchar_t)));
            RegCloseKey(hk);

            const std::wstring cmdKey = base + L"\\command";
            if (RegCreateKeyExW(HKEY_CURRENT_USER, cmdKey.c_str(), 0, NULL, 0,
                                KEY_WRITE, NULL, &hk, NULL) == ERROR_SUCCESS) {
                const std::wstring cmd = std::wstring(L"\"") + exe + L"\" " + v.arg + L" \"%1\"";
                RegSetValueExW(hk, NULL, 0, REG_SZ, (const BYTE*)cmd.c_str(),
                               (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
                RegCloseKey(hk);
            }
        }
    }
}

// 删除已注册的右键菜单项
static void UnregisterShellMenu() {
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Classes\\*\\shell\\FileEncryptor.Encrypt");
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Classes\\*\\shell\\FileEncryptor.SecureDelete");
}

// 按设置注册或注销右键菜单。启动时与设置保存后各调一次。
static void ApplyShellMenuSetting() {
    if (Settings().shellMenu) RegisterShellMenu();
    else                      UnregisterShellMenu();
}

// 把请求转发给已在运行的实例；成功返回 true
static bool ForwardToExisting(const LaunchRequest& req) {
    if (req.files.empty()) return false;
    const std::vector<BYTE> buf = PackLaunch(req);

    // 第一个实例可能还在建窗口，重试几秒（右键多选时会同时冒出多个进程）
    for (int i = 0; i < 60; ++i) {
        HWND h = FindWindowW(L"FileEncryptorGUI", NULL);
        if (h) {
            COPYDATASTRUCT cds = {};
            cds.dwData = kLaunchCopyDataId;
            cds.cbData = (DWORD)buf.size();
            cds.lpData = (void*)buf.data();
            if (SendMessageW(h, WM_COPYDATA, 0, (LPARAM)&cds)) return true;
        }
        Sleep(100);
    }
    return false;
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nShowCmd) {
    CleanupOldVersion();   // 上次自动更新留下的 <exe>.old 在这里删掉
    (void)hPrevInstance; (void)lpCmdLine; // 未使用的参数

    g_exe_dir = GetExeDirectoryW();

    // 必须在创建任何窗口之前声明 DPI 感知。
    // 默认进程是 DPI 未感知的，系统会把整个窗口位图拉伸，导致在 125% / 150% 等
    // 缩放下界面发虚；声明为系统级感知后，UiPx() 按真实 DPI 计算尺寸，界面清晰。
    // 这里用 SetProcessDPIAware()（Vista+，user32 一直导出），
    // 不用 SetProcessDpiAwarenessContext()——那是 Win10 1607+ 的导出，
    // 静态链接会让程序在 Win7/8 上因找不到入口点而无法启动。
    SetProcessDPIAware();

    // 文件/文件夹选择对话框需要 COM
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    // 读取设置并应用语言 / 主题
    SettingsLoad();
    g_langEnglish = LangIsEnglish(Settings().language);

    // ---- 资源管理器右键菜单：命令行请求 + 单实例转发 ----
    const LaunchRequest launch = ParseLaunchArgs();

    HANDLE hSingle = CreateMutexW(NULL, TRUE, L"FileEncryptor.SingleInstance");
    const bool isFirstInstance = (hSingle != NULL && GetLastError() != ERROR_ALREADY_EXISTS);
    // 注意：判据是「有没有文件」，不能是「有没有显式开关」——
    // 直接双击 / 命令行传 .enc 文件时时 kind 是 None，旧写法会把请求整个丢掉，
    // 表现为「拖进去能解密，但 FileEncryptor.exe xxx.enc 什么都不做」。
    if (!isFirstInstance && !launch.files.empty()) {
        // 已有实例在跑：把文件交过去，自己立刻退出
        if (ForwardToExisting(launch)) return 0;
        // 转发失败（对方还没建好窗口）就自己当第一个实例继续
    }

    // 菜单项标题跟随语言，且每次启动都刷新，exe 移动过也能自动纠正；
    // 设置里关掉时会顺手把已注册的菜单项删掉
    ApplyShellMenuSetting();

    if (!launch.files.empty()) {
        g_pendingLaunch = launch.files;
        g_pendingKind = (int)launch.kind;
        g_hasPendingLaunch = true;
    }

    INITCOMMONCONTROLSEX icex;
    icex.dwSize = sizeof(icex);
    icex.dwICC = ICC_BAR_CLASSES | ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icex);

    // 主题：先应用用户覆盖（跟随系统/浅色/深色），再预热调色板与字体
    UiSetThemeOverride((int)Settings().theme);
    UiThemeInit();

    WNDCLASSEXW wc = { 0 };
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = NULL;   // 背景由 WM_PAINT 绘制（支持深色模式）
    wc.lpszClassName = L"FileEncryptorGUI";
    wc.hIcon = LoadIconW(hInstance, MAKEINTRESOURCEW(IDI_APPICON));
    wc.hIconSm = wc.hIcon;
    RegisterClassExW(&wc);

    // 以“客户端区域”为目标尺寸；初始为空闲时的紧凑高度
    // WS_CLIPCHILDREN 必须加：否则父窗口 WM_PAINT 会把整块客户区刷成背景色，
    // 覆盖掉子控件（尤其是刚由 ShowWindow 显示出来的取消按钮）。
    const DWORD style = (WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX & ~WS_THICKFRAME) | WS_CLIPCHILDREN;
    RECT rcDesired = { 0, 0, MainClientWidth(), MainClientHeight(false) };
    AdjustWindowRectEx(&rcDesired, style, FALSE, 0);

    HWND hWnd = CreateWindowExW(0, L"FileEncryptorGUI", L"",
        style, CW_USEDEFAULT, CW_USEDEFAULT,
        rcDesired.right - rcDesired.left, rcDesired.bottom - rcDesired.top,
        NULL, NULL, hInstance, NULL);

    if (!hWnd) return 0;

    ShowWindow(hWnd, nShowCmd);
    UpdateWindow(hWnd);

    // 初始焦点放在「加密文件」按钮：键盘用户不必先点鼠标，
    // 可以直接 Tab / Shift+Tab 循环焦点、Enter 或空格触发。
    if (g_hBtn1) SetFocus(g_hBtn1);

    MSG msg;
    while (GetMessage(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    return (int)msg.wParam;
}
