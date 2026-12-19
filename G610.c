/*
 * ============================================================================
 *  长城 G610 / GW-G610  (PAW3311)  本地驱动
 *  ---------------------------------------------------------------------------
 *  完全离线，不联网、不装服务、不写注册表。
 *  直接通过 HID 与接收器通信，协议与官方网页驱动 (yjx2012.com) 一致。
 *
 *  设备:  VID_A8A5 / VID_A8A4   PID_2255    接口 MI_02 (UsagePage 0xFF01/0x10)
 *  帧:    65 字节, [0]=reportID(0) [1]=0x55(host) / 0xAA(device) [2]=cmd
 *
 *  构建:  见 build.ps1
 * ============================================================================
 */
#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <windowsx.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <stdarg.h>
#include <process.h>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "hid.lib")
#pragma comment(lib, "setupapi.lib")

#define APP_TITLE   L"\u957F\u57CE G610 \u9F20\u6807\u9A71\u52A8  (\u672C\u5730\u7248)"
#define WND_CLASS   L"G610LocalDriverWnd"

#define REP_LEN     65
#define CMD_HDR     0x55
#define RSP_HDR     0xAA

/* ---- 命令号(取自官方网页驱动) ---- */
#define CMD_VER     0x03
#define CMD_DONGLE  0x04
#define CMD_KEYS_R  0x08
#define CMD_CFG_R   0x0E
#define CMD_CFG_W   0x0F
#define CMD_STATUS  0xED
#define CMD_BATTERY 0x30
#define CMD_INFO    0x52

/* ---- 配置结构 ---- */
typedef struct {
    BYTE  light_mode;      /* 0..13 */
    BYTE  report_rate;     /* 0=125 1=250 2=500 3=1000 */
    BYTE  dpi_count;       /* 实际读到 6 */
    BYTE  dpi_index;       /* 0..5 当前生效档 */
    WORD  dpi[6];
    BYTE  scroll_flag;     /* 0=正向 1=反向 */
    BYTE  lod_value;       /* 1 / 2 mm */
    BYTE  sensor_flag;
    BYTE  key_respond;
    BYTE  sleep_light;
    BYTE  highspeed_mode;
    BYTE  wakeup_flag;
    BYTE  move_light_flag;
} Cfg;

/* ---- DPI 范围（与官方 GW-G610 产品配置一致） ---- */
#define DPI_MIN     200
#define DPI_MAX     24000

/* ---- 异步 HID 工作任务 ---- */
enum {
    OP_CONNECT = 1,
    OP_WRITE,
    OP_RELOAD,
    OP_BATTERY
};

typedef struct {
    int  op;
    UINT seq;
    Cfg  cfg;
} Req;

typedef struct {
    int   op;
    UINT  seq;
    BOOL  opened;
    BOOL  cfgOk;
    BOOL  wireless;
    Cfg   cfg;
    wchar_t name[64];
    BOOL  hasBatt;
    int   batt;
    BOOL  charging;
    BOOL  ok;
} OpResult;

#define WM_APP_RESULT  (WM_APP + 1)
#define WQ_CAP         32

/* ---- 全局 ---- */
static Cfg     g_cfg;
static BOOL    g_online   = FALSE;
static BOOL    g_cfgValid = FALSE;
static BOOL    g_wireless = TRUE;
static int     g_batt     = -1;
static BOOL    g_charging = FALSE;
static wchar_t g_name[64] = L"-";
static wchar_t g_status[128] = L"\u6B63\u5728\u67E5\u627E\u9F20\u6807\u2026"; /* 正在查找鼠标 */
static ULONGLONG g_statusTick = 0;

static HWND    g_hwnd;
static HFONT   g_font, g_fontB, g_fontS, g_fontNum;
static int     g_dpi = 96;
static int     g_hover = -1;
static int     g_press = -1;
static BOOL    g_suppressCommit = FALSE;
static UINT    g_writeSeq = 0;
static BOOL    g_connecting = FALSE;
static BOOL    g_pollPending = FALSE;

/* ---- 工作线程状态 ---- */
static HANDLE  g_wdev = INVALID_HANDLE_VALUE;
static BOOL    g_wwireless = TRUE;
static CRITICAL_SECTION g_qcs;
static HANDLE  g_qevent = NULL;
static HANDLE  g_wthread = NULL;
static Req     g_q[WQ_CAP];
static int     g_qhead = 0, g_qtail = 0, g_qcount = 0;
static BOOL    g_qstop = FALSE;
static BOOL    g_workerInit = FALSE;

#define S(v)  MulDiv((v), g_dpi, 96)

/* ============================ HID 收发 ============================ */

static int xfer(HANDLE h, const BYTE *cmd, BYTE *resp, DWORD ms)
{
    OVERLAPPED wo, ro;
    DWORD done = 0;
    int ok = 0;
    memset(&wo, 0, sizeof(wo));
    memset(&ro, 0, sizeof(ro));
    wo.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    ro.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!wo.hEvent || !ro.hEvent) goto out;

    /* 丢弃残留输入报告（最多 4 份）。
       注意：CancelIoEx 不会等待取消完成，必须用 GetOverlappedResult(..., TRUE)
       等这次 IRP 真正结束后，才能复用 ro/resp。 */
    for (int k = 0; k < 4; k++) {
        DWORD d2 = 0;
        ResetEvent(ro.hEvent);
        if (ReadFile(h, resp, REP_LEN, &d2, &ro)) {
            continue;                    /* 同步读到一份残留，继续检查下一份 */
        }
        if (GetLastError() != ERROR_IO_PENDING) break;
        if (WaitForSingleObject(ro.hEvent, 20) == WAIT_OBJECT_0) {
            if (!GetOverlappedResult(h, &ro, &d2, FALSE)) break;
            continue;                    /* 又清掉一份残留 */
        }
        CancelIoEx(h, &ro);
        GetOverlappedResult(h, &ro, &d2, TRUE);   /* 等待取消/完成 */
        break;
    }

    ResetEvent(wo.hEvent);
    done = 0;
    if (!WriteFile(h, cmd, REP_LEN, &done, &wo)) {
        if (GetLastError() != ERROR_IO_PENDING) goto out;
        if (WaitForSingleObject(wo.hEvent, ms) != WAIT_OBJECT_0) {
            CancelIoEx(h, &wo);
            GetOverlappedResult(h, &wo, &done, TRUE);
            goto out;
        }
        if (!GetOverlappedResult(h, &wo, &done, FALSE)) goto out;
    }
    if (done != REP_LEN) goto out;

    ResetEvent(ro.hEvent);
    memset(resp, 0, REP_LEN);
    done = 0;
    if (!ReadFile(h, resp, REP_LEN, &done, &ro)) {
        if (GetLastError() != ERROR_IO_PENDING) goto out;
        if (WaitForSingleObject(ro.hEvent, ms) != WAIT_OBJECT_0) {
            CancelIoEx(h, &ro);
            GetOverlappedResult(h, &ro, &done, TRUE);
            goto out;
        }
        if (!GetOverlappedResult(h, &ro, &done, FALSE)) goto out;
    }
    if (done != REP_LEN) goto out;
    ok = 1;
out:
    if (wo.hEvent) CloseHandle(wo.hEvent);
    if (ro.hEvent) CloseHandle(ro.hEvent);
    return ok;
}

/* 打开 MI_02 (FF01/10) */
static HANDLE open_dev(BOOL *wireless)
{
    HDEVINFO di;
    SP_DEVICE_INTERFACE_DATA did;
    GUID guid;
    DWORD i = 0;
    HANDLE ret = INVALID_HANDLE_VALUE;

    HidD_GetHidGuid(&guid);
    di = SetupDiGetClassDevsW(&guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (di == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;

    did.cbSize = sizeof(did);
    while (SetupDiEnumDeviceInterfaces(di, NULL, &guid, i++, &did)) {
        DWORD need = 0;
        PSP_DEVICE_INTERFACE_DETAIL_DATA_W det;
        HIDD_ATTRIBUTES attr;
        PHIDP_PREPARSED_DATA ppd = NULL;
        HIDP_CAPS caps;

        SetupDiGetDeviceInterfaceDetailW(di, &did, NULL, 0, &need, NULL);
        if (!need) continue;
        det = (PSP_DEVICE_INTERFACE_DETAIL_DATA_W)malloc(need);
        if (!det) continue;
        det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(di, &did, det, need, NULL, NULL)) { free(det); continue; }

        HANDLE h = CreateFileW(det->DevicePath, GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                               OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        free(det);
        if (h == INVALID_HANDLE_VALUE) continue;

        attr.Size = sizeof(attr);
        if (!HidD_GetAttributes(h, &attr) ||
            (attr.VendorID != 0xA8A5 && attr.VendorID != 0xA8A4) ||
            attr.ProductID != 0x2255) { CloseHandle(h); continue; }

        if (!HidD_GetPreparsedData(h, &ppd)) { CloseHandle(h); continue; }
        if (HidP_GetCaps(ppd, &caps) != HIDP_STATUS_SUCCESS ||
            caps.UsagePage != 0xFF01 || caps.Usage != 0x10) {
            HidD_FreePreparsedData(ppd);
            CloseHandle(h);
            continue;
        }
        HidD_FreePreparsedData(ppd);

        ret = h;
        if (wireless) *wireless = (attr.VendorID == 0xA8A5);
        break;
    }
    SetupDiDestroyDeviceInfoList(di);
    return ret;
}

/* ============================ 协议层 ============================ */

/* 出厂默认值：官方 mouse_info_mouseproduct.json 的 DefaultProfile.defaultConfig */
static void cfg_default(Cfg *c)
{
    memset(c, 0, sizeof(*c));
    c->light_mode   = 0;
    c->report_rate  = 3;
    c->dpi_count    = 6;
    c->dpi_index    = 1;
    c->dpi[0] = 800;  c->dpi[1] = 1600; c->dpi[2] = 3200;
    c->dpi[3] = 6400; c->dpi[4] = 12000; c->dpi[5] = 24000;
    c->scroll_flag  = 0;
    c->lod_value    = 1;
    c->sensor_flag  = 0;
    c->key_respond  = 8;
    c->sleep_light  = 10;
    c->highspeed_mode = 0;
    c->wakeup_flag  = 0;
    c->move_light_flag = 0;
}

/* 设备配置区未初始化时，官方 JS 的通用兜底值（与产品出厂值不同） */
static void cfg_fallback_uninit(Cfg *c)
{
    memset(c, 0, sizeof(*c));
    c->light_mode   = 0;
    c->report_rate  = 3;
    c->dpi_count    = 6;
    c->dpi_index    = 2;
    c->dpi[0] = 800;  c->dpi[1] = 1600; c->dpi[2] = 2400;
    c->dpi[3] = 3200; c->dpi[4] = 5000; c->dpi[5] = 12000;
    c->scroll_flag  = 0;
    c->lod_value    = 1;
    c->sensor_flag  = 53;
    c->key_respond  = 8;
    c->sleep_light  = 10;
    c->highspeed_mode = 0;
    c->wakeup_flag  = 1;
    c->move_light_flag = 1;
}

static int cfg_read(HANDLE h, Cfg *c)
{
    BYTE cmd[REP_LEN], rsp[REP_LEN];
    if (h == INVALID_HANDLE_VALUE) return 0;
    memset(cmd, 0, sizeof(cmd));
    cmd[1] = CMD_HDR; cmd[2] = CMD_CFG_R; cmd[3] = 0x01; cmd[4] = 0x0B; cmd[5] = 0x30;
    if (!xfer(h, cmd, rsp, 700)) return 0;
    if (rsp[1] != RSP_HDR || rsp[2] != CMD_CFG_R) return 0;

    /* 全 0 或全 FF 视为未初始化 */
    if ((rsp[14] == 0 && rsp[15] == 0 && rsp[16] == 0) ||
        (rsp[14] == 0xFF && rsp[15] == 0xFF && rsp[16] == 0xFF)) {
        cfg_fallback_uninit(c);
        return 1;
    }

    c->light_mode  = rsp[10];
    c->report_rate = rsp[11] ? (BYTE)(rsp[11] - 1) : 0;
    if (c->report_rate > 3) c->report_rate = 3;
    c->dpi_count   = rsp[12] ? rsp[12] : 6;
    c->dpi_index   = rsp[13] ? (BYTE)(rsp[13] - 1) : 0;
    if (c->dpi_index > 5) c->dpi_index = 0;
    for (int k = 0; k < 6; k++) {
        int v = rsp[14 + k * 2] | (rsp[15 + k * 2] << 8);
        if (v < 50) v = 50;
        if (v > 50000) v = 50000;
        c->dpi[k] = (WORD)v;
    }
    c->scroll_flag      = rsp[49];
    c->lod_value        = rsp[50];
    c->sensor_flag      = rsp[51];
    c->key_respond      = rsp[52];
    c->sleep_light      = rsp[53];
    c->highspeed_mode   = rsp[54];
    c->wakeup_flag      = (rsp[55] >> 4) & 0x0F;
    c->move_light_flag  = rsp[55] & 0x0F;
    return 1;
}

static int cfg_write(HANDLE h, const Cfg *c)
{
    BYTE cmd[REP_LEN], rsp[REP_LEN];
    if (h == INVALID_HANDLE_VALUE) return 0;
    memset(cmd, 0, sizeof(cmd));
    cmd[0] = 0x00;
    cmd[1] = CMD_HDR; cmd[2] = CMD_CFG_W;
    cmd[3] = 0xAE; cmd[4] = 0x0A; cmd[5] = 0x2F;
    cmd[6] = 1; cmd[7] = 1; cmd[8] = 1; cmd[9] = 0;
    cmd[10] = c->light_mode;
    cmd[11] = (BYTE)(c->report_rate + 1);
    cmd[12] = c->dpi_count ? c->dpi_count : 6;
    cmd[13] = (BYTE)(c->dpi_index + 1);
    for (int k = 0; k < 6; k++) {
        cmd[14 + k * 2] = (BYTE)(c->dpi[k] & 0xFF);
        cmd[15 + k * 2] = (BYTE)(c->dpi[k] >> 8);
    }
    cmd[49] = c->scroll_flag;
    cmd[50] = c->lod_value;
    cmd[51] = c->sensor_flag;
    cmd[52] = c->key_respond;
    cmd[53] = c->sleep_light;
    cmd[54] = c->highspeed_mode;
    cmd[55] = (BYTE)(((c->wakeup_flag & 0x0F) << 4) | (c->move_light_flag & 0x0F));
    if (!xfer(h, cmd, rsp, 900)) return 0;
    return (rsp[1] == RSP_HDR && rsp[2] == CMD_CFG_W) ? 1 : 0;
}

static int read_battery(HANDLE h, int *pct, BOOL *chg)
{
    BYTE cmd[REP_LEN], rsp[REP_LEN];
    if (h == INVALID_HANDLE_VALUE) return 0;
    memset(cmd, 0, sizeof(cmd));
    cmd[1] = CMD_HDR; cmd[2] = CMD_BATTERY; cmd[3] = 0x01;
    cmd[4] = 0x0B; cmd[5] = 0x2E;
    cmd[6] = 1; cmd[7] = 1; cmd[8] = 1;
    if (!xfer(h, cmd, rsp, 1200)) return 0;
    if (rsp[1] != RSP_HDR || rsp[2] != CMD_BATTERY) return 0;
    if (pct) *pct = (rsp[9] <= 100) ? (int)rsp[9] : -1;
    if (chg) *chg = rsp[10] ? TRUE : FALSE;
    return 1;
}

static int read_name(HANDLE h, wchar_t *out, int cch)
{
    BYTE cmd[REP_LEN], rsp[REP_LEN];
    char tmp[32] = {0};
    if (h == INVALID_HANDLE_VALUE || !out || cch <= 0) return 0;
    memset(cmd, 0, sizeof(cmd));
    cmd[1] = CMD_HDR; cmd[2] = CMD_INFO; cmd[3] = 0x01; cmd[5] = 0x1A;
    if (!xfer(h, cmd, rsp, 700)) return 0;
    if (rsp[1] != RSP_HDR || rsp[2] != CMD_INFO) return 0;
    if (rsp[9] == 0) { wcscpy_s(out, cch, L"-"); return 1; }
    memcpy(tmp, rsp + 10, 23);
    tmp[23] = 0;
    if (!tmp[0]) { wcscpy_s(out, cch, L"-"); return 1; }
    if (MultiByteToWideChar(CP_ACP, 0, tmp, -1, out, cch) <= 0)
        wcscpy_s(out, cch, L"-");
    return 1;
}

/* ============================ 工作线程 ============================ */

static BOOL post_request(int op, const Cfg *cfg, UINT seq)
{
    BOOL added = FALSE;
    if (!g_qevent) return FALSE;
    EnterCriticalSection(&g_qcs);
    if (!g_qstop && g_qcount < WQ_CAP) {
        if (op == OP_CONNECT || op == OP_BATTERY) {
            int idx = g_qhead;
            for (int k = 0; k < g_qcount; k++) {
                if (g_q[idx].op == op) {
                    LeaveCriticalSection(&g_qcs);
                    return TRUE;
                }
                idx = (idx + 1) % WQ_CAP;
            }
        }
        Req *r = &g_q[g_qtail];
        r->op = op;
        r->seq = seq;
        if (cfg) r->cfg = *cfg;
        else memset(&r->cfg, 0, sizeof(r->cfg));
        g_qtail = (g_qtail + 1) % WQ_CAP;
        g_qcount++;
        SetEvent(g_qevent);
        added = TRUE;
    }
    LeaveCriticalSection(&g_qcs);
    return added;
}

static void request_connect(void)
{
    if (g_connecting) return;
    if (post_request(OP_CONNECT, NULL, 0)) g_connecting = TRUE;
}

static void worker_connect_common(OpResult *res)
{
    BOOL justOpened = FALSE;
    if (g_wdev == INVALID_HANDLE_VALUE) {
        BOOL wl = TRUE;
        HANDLE h = open_dev(&wl);
        if (h == INVALID_HANDLE_VALUE) {
            res->opened = FALSE;
            res->cfgOk  = FALSE;
            return;
        }
        g_wdev = h;
        g_wwireless = wl;
        justOpened = TRUE;
    }
    res->opened = TRUE;
    res->wireless = g_wwireless;

    Cfg c;
    if (!cfg_read(g_wdev, &c)) {
        CloseHandle(g_wdev);
        g_wdev = INVALID_HANDLE_VALUE;
        res->cfgOk = FALSE;
        return;
    }
    res->cfgOk = TRUE;
    res->cfg = c;
    if (justOpened) {
        if (!read_name(g_wdev, res->name, 64))
            wcscpy_s(res->name, 64, L"-");
    }
    if (read_battery(g_wdev, &res->batt, &res->charging))
        res->hasBatt = TRUE;
    else {
        res->hasBatt = FALSE;
        res->batt = -1;
        res->charging = FALSE;
    }
}

static unsigned __stdcall worker_main(void *arg)
{
    (void)arg;
    for (;;) {
        WaitForSingleObject(g_qevent, INFINITE);
        EnterCriticalSection(&g_qcs);
        if (g_qstop) { LeaveCriticalSection(&g_qcs); break; }
        if (g_qcount == 0) {
            ResetEvent(g_qevent);
            LeaveCriticalSection(&g_qcs);
            continue;
        }
        Req req = g_q[g_qhead];
        g_qhead = (g_qhead + 1) % WQ_CAP;
        g_qcount--;
        if (g_qcount == 0) ResetEvent(g_qevent);
        LeaveCriticalSection(&g_qcs);

        OpResult *res = (OpResult *)calloc(1, sizeof(*res));
        if (!res) continue;
        res->op = req.op;
        res->seq = req.seq;

        switch (req.op) {
        case OP_CONNECT:
        case OP_RELOAD:
            worker_connect_common(res);
            break;
        case OP_WRITE:
            if (g_wdev != INVALID_HANDLE_VALUE)
                res->ok = cfg_write(g_wdev, &req.cfg) ? TRUE : FALSE;
            break;
        case OP_BATTERY:
            if (g_wdev != INVALID_HANDLE_VALUE)
                res->ok = read_battery(g_wdev, &res->batt, &res->charging) ? TRUE : FALSE;
            if (!res->ok && g_wdev != INVALID_HANDLE_VALUE) {
                CloseHandle(g_wdev);
                g_wdev = INVALID_HANDLE_VALUE;
            }
            break;
        }

        EnterCriticalSection(&g_qcs);
        BOOL stopping = g_qstop;
        LeaveCriticalSection(&g_qcs);
        if (stopping || !PostMessageW(g_hwnd, WM_APP_RESULT, 0, (LPARAM)res))
            free(res);
    }
    if (g_wdev != INVALID_HANDLE_VALUE) {
        CloseHandle(g_wdev);
        g_wdev = INVALID_HANDLE_VALUE;
    }
    return 0;
}

static void start_worker(void)
{
    InitializeCriticalSection(&g_qcs);
    g_workerInit = TRUE;
    g_qevent = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_qhead = g_qtail = g_qcount = 0;
    g_qstop = FALSE;
    g_connecting = FALSE;
    g_pollPending = FALSE;
    g_wdev = INVALID_HANDLE_VALUE;
    g_wthread = (g_qevent && g_qevent != INVALID_HANDLE_VALUE)
        ? (HANDLE)_beginthreadex(NULL, 0, worker_main, NULL, 0, NULL) : NULL;
    if (!g_wthread) {
        if (g_qevent && g_qevent != INVALID_HANDLE_VALUE) CloseHandle(g_qevent);
        g_qevent = NULL;
        return;
    }
    request_connect();
}

static void stop_worker(void)
{
    if (!g_workerInit) return;
    if (g_wthread) {
        EnterCriticalSection(&g_qcs);
        g_qstop = TRUE;
        SetEvent(g_qevent);
        LeaveCriticalSection(&g_qcs);
        WaitForSingleObject(g_wthread, INFINITE);
        CloseHandle(g_wthread);
        g_wthread = NULL;
    }
    if (g_qevent) { CloseHandle(g_qevent); g_qevent = NULL; }
    DeleteCriticalSection(&g_qcs);
    g_workerInit = FALSE;
}

/* ============================ 界面 ============================ */

typedef struct { RECT rc; int id; } Btn;
static Btn g_btn[64];
static int g_nbtn;

enum {
    ID_RATE   = 1000,
    ID_DPI    = 1100,
    ID_LOD    = 1300,
    ID_SCROLL = 1400,
    ID_ACT    = 1500
};

static const wchar_t *RATE_TXT[] = { L"125", L"250", L"500", L"1000" };
static const wchar_t *ACT_TXT[]  = {
    L"\u4ECE\u9F20\u6807\u91CD\u8BFB", L"\u6062\u590D\u51FA\u5382\u8BBE\u7F6E"
};

static HWND g_edDpi[6];
static WNDPROC g_oldEditProc;
static LRESULT CALLBACK EditProc(HWND h, UINT m, WPARAM w, LPARAM l);

static void add_btn(int x, int y, int w, int h, int id)
{
    if (g_nbtn >= 64) return;
    g_btn[g_nbtn].rc.left = x;  g_btn[g_nbtn].rc.top = y;
    g_btn[g_nbtn].rc.right = x + w; g_btn[g_nbtn].rc.bottom = y + h;
    g_btn[g_nbtn].id = id;
    g_nbtn++;
}

static void set_fonts(void)
{
    if (g_font)  DeleteObject(g_font);
    if (g_fontB) DeleteObject(g_fontB);
    if (g_fontS) DeleteObject(g_fontS);
    if (g_fontNum) DeleteObject(g_fontNum);

    g_font  = CreateFontW(-S(14), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                          OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                          DEFAULT_PITCH, L"Microsoft YaHei UI");
    g_fontB = CreateFontW(-S(15), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET,
                          OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                          DEFAULT_PITCH, L"Microsoft YaHei UI");
    g_fontS = CreateFontW(-S(12), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                          OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                          DEFAULT_PITCH, L"Microsoft YaHei UI");
    g_fontNum = CreateFontW(-S(13), 0, 0, 0, FW_MEDIUM, 0, 0, 0, DEFAULT_CHARSET,
                            OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                            DEFAULT_PITCH, L"Consolas");
}

static void layout(void)
{
    /* 统一网格：卡片 20..540，内容 38..522，宽 484 */
    const int x0 = 38, iw = 484;

    g_nbtn = 0;

    /* --- 回报率：4 等分撑满 --- */
    {
        int w = (iw - 3 * 8) / 4;                 /* 115 */
        for (int i = 0; i < 4; i++)
            add_btn(S(x0 + i * (w + 8)), S(134), S(w), S(30), ID_RATE + i);
    }

    /* --- DPI：6 等分撑满 --- */
    {
        int w = (iw - 5 * 8) / 6;                 /* 74 */
        for (int i = 0; i < 6; i++) {
            int bx = S(x0 + i * (w + 8));
            /* EDIT 高度贴合字高并垂直居中，避免单行 EDIT 文本贴顶 */
            if (g_edDpi[i]) MoveWindow(g_edDpi[i], bx + S(1), S(233), S(w - 2), S(15), TRUE);
            add_btn(bx, S(264), S(w), S(30), ID_DPI + i);
        }
    }

    /* --- 其他：一行两组，右端对齐到 522 --- */
    add_btn(S(116), S(337), S(76), S(28), ID_LOD + 0);
    add_btn(S(200), S(337), S(76), S(28), ID_LOD + 1);
    add_btn(S(362), S(337), S(76), S(28), ID_SCROLL + 0);
    add_btn(S(446), S(337), S(76), S(28), ID_SCROLL + 1);

    /* --- 操作按钮：居中 --- */
    add_btn(S(132), S(396), S(140), S(38), ID_ACT + 0);
    add_btn(S(288), S(396), S(140), S(38), ID_ACT + 1);
}

/* ---------- 绘图小工具 ---------- */

static void fill_round(HDC dc, RECT r, int rad, COLORREF fill, COLORREF line)
{
    HBRUSH br = CreateSolidBrush(fill);
    HPEN   pn = CreatePen(PS_SOLID, 1, line);
    HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pn);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, rad, rad);
    SelectObject(dc, ob); SelectObject(dc, op);
    DeleteObject(br); DeleteObject(pn);
}

static void text_at(HDC dc, int x, int y, int w, int h, const wchar_t *s,
                    COLORREF col, HFONT f, UINT flags)
{
    HGDIOBJ of = SelectObject(dc, f);
    SetTextColor(dc, col);
    SetBkMode(dc, TRANSPARENT);
    RECT r = { x, y, x + w, y + h };
    DrawTextW(dc, s, -1, &r, flags | DT_NOPREFIX);
    SelectObject(dc, of);
}

/* 配色 */
#define C_BG      RGB(0x16,0x17,0x1B)
#define C_CARD    RGB(0x1E,0x20,0x26)
#define C_LINE    RGB(0x2C,0x2F,0x37)
#define C_TXT     RGB(0xE6,0xE8,0xEC)
#define C_DIM     RGB(0x8A,0x90,0x9A)
#define C_ACC     RGB(0x4C,0x8D,0xFF)
#define C_SELBG   RGB(0x23,0x3A,0x63)
#define C_BTNBG   RGB(0x26,0x29,0x31)
#define C_BTNHV   RGB(0x2F,0x33,0x3D)
#define C_GREEN   RGB(0x3F,0xD1,0x7A)
#define C_HINT    RGB(0x7A,0x80,0x8A)
#define C_EDBG    RGB(0x1A,0x1C,0x23)
#define C_SELIN   RGB(0x22,0x31,0x4E)

static void draw_btn(HDC dc, const Btn *b, const wchar_t *txt, BOOL sel, BOOL hot)
{
    COLORREF bg = sel ? C_SELBG : (hot ? C_BTNHV : C_BTNBG);
    COLORREF ln = sel ? C_ACC   : C_LINE;
    COLORREF fg = sel ? RGB(0x9E,0xC4,0xFF) : C_TXT;
    fill_round(dc, b->rc, S(7), bg, ln);
    text_at(dc, b->rc.left, b->rc.top, b->rc.right - b->rc.left,
            b->rc.bottom - b->rc.top, txt, fg, sel ? g_fontB : g_font,
            DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

static void paint(HDC dc0)
{
    RECT rcC;
    HDC dc;
    HBITMAP bmp;
    HGDIOBJ oldBmp;
    const int cx = 20, cw = 520, x0 = 38, iw = 484;

    GetClientRect(g_hwnd, &rcC);
    dc  = CreateCompatibleDC(dc0);
    if (!dc) return;
    bmp = CreateCompatibleBitmap(dc0, rcC.right, rcC.bottom);
    if (!bmp) { DeleteDC(dc); return; }
    oldBmp = SelectObject(dc, bmp);

    { HBRUSH b = CreateSolidBrush(C_BG); FillRect(dc, &rcC, b); DeleteObject(b); }

    /* ===== 头部 18..96 ===== */
    {
        RECT r = { S(cx), S(18), S(cx + cw), S(84) };
        fill_round(dc, r, S(10), C_CARD, C_LINE);

        HBRUSH b = CreateSolidBrush(g_online ? C_GREEN : RGB(0x6B,0x6F,0x78));
        HGDIOBJ ob = SelectObject(dc, b);
        HGDIOBJ op = SelectObject(dc, GetStockObject(NULL_PEN));
        Ellipse(dc, S(x0), S(28), S(x0 + 12), S(40));
        SelectObject(dc, ob); SelectObject(dc, op);
        DeleteObject(b);

        text_at(dc, S(x0 + 20), S(24), S(300), S(22),
                g_online ? L"已连接" : L"未连接",
                g_online ? C_TXT : C_DIM, g_fontB, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        if (g_online) {
            wchar_t info[96];
            const wchar_t *mode = g_wireless ? L"2.4G" : L"有线";
            COLORREF bc = C_DIM;
            if (g_batt >= 50)      bc = C_GREEN;
            else if (g_batt >= 20) bc = RGB(0xE8, 0xC0, 0x5A);
            else if (g_batt >= 0)  bc = RGB(0xE0, 0x6C, 0x6C);

            if (g_batt >= 0)
                swprintf_s(info, 96, L"%s  \u00B7  \u7535\u91CF %d%%%s", mode, g_batt,
                           g_charging ? L"  \u5145\u7535\u4E2D" : L"");
            else
                swprintf_s(info, 96, L"%s", mode);

            text_at(dc, S(x0 + iw - 250), S(24), S(250), S(22), info, bc, g_fontS,
                    DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        }

        wchar_t nm[96];
        swprintf_s(nm, 96, L"\u8BBE\u5907\uFF1A%s", g_name);
        text_at(dc, S(x0), S(50), S(iw), S(20), nm, C_DIM, g_fontS,
                DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    }

    /* ===== 回报率 106..186 ===== */
    {
        RECT r = { S(cx), S(94), S(cx + cw), S(174) };
        fill_round(dc, r, S(10), C_CARD, C_LINE);
        text_at(dc, S(x0), S(100), S(240), S(22),
                L"\u56DE\u62A5\u7387\uFF08Hz\uFF09", C_TXT, g_fontB,
                DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        text_at(dc, S(x0), S(101), S(iw), S(20),
                L"\u6709\u7EBF\u6A21\u5F0F\u56FA\u5B9A 1000", C_HINT, g_fontS,
                DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    }

    /* ===== DPI 196..318 ===== */
    {
        RECT r = { S(cx), S(184), S(cx + cw), S(306) };
        fill_round(dc, r, S(10), C_CARD, C_LINE);
        text_at(dc, S(x0), S(190), S(120), S(22),
                L"DPI \u6863\u4F4D", C_TXT, g_fontB,
                DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        text_at(dc, S(x0 + 80), S(191), S(iw - 80), S(20),
                L"\u6BCF\u6863\u6570\u503C\u53EF\u76F4\u63A5\u4FEE\u6539\uFF0C\u4E0B\u65B9\u6309\u94AE\u5207\u6362\u5F53\u524D\u6863",
                C_HINT, g_fontS, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    }

    /* ===== DPI 输入框底（EDIT 本身透明，背景画在这里） ===== */
    {
        int w = (iw - 5 * 8) / 6;
        for (int i = 0; i < 6; i++) {
            BOOL sel = ((int)g_cfg.dpi_index == i);
            RECT r = { S(x0 + i * (w + 8)), S(226),
                       S(x0 + i * (w + 8) + w), S(256) };
            fill_round(dc, r, S(7),
                       sel ? C_SELIN : C_EDBG,
                       sel ? C_ACC : C_LINE);
        }
    }

    /* ===== 其他 316..386 ===== */
    {
        RECT r = { S(cx), S(316), S(cx + cw), S(386) };
        fill_round(dc, r, S(10), C_CARD, C_LINE);
        text_at(dc, S(38), S(337), S(70), S(28),
                L"\u9759\u6B62\u9AD8\u5EA6", C_DIM, g_fontS,
                DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        text_at(dc, S(284), S(337), S(70), S(28),
                L"\u6EDA\u8F6E\u65B9\u5411", C_DIM, g_fontS,
                DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    }

    /* ===== 按钮 ===== */
    for (int i = 0; i < g_nbtn; i++) {
        const Btn *b = &g_btn[i];
        BOOL hot = (g_hover == i);
        int  id = b->id;

        if (id >= ID_RATE && id < ID_RATE + 4) {
            int idx = id - ID_RATE;
            if (!g_wireless) {
                if (idx == 3) {
                    draw_btn(dc, b, RATE_TXT[idx], TRUE, FALSE);
                } else {
                    fill_round(dc, b->rc, S(7), C_BTNBG, C_LINE);
                    text_at(dc, b->rc.left, b->rc.top, b->rc.right - b->rc.left,
                            b->rc.bottom - b->rc.top, RATE_TXT[idx], C_HINT, g_font,
                            DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                }
            } else {
                draw_btn(dc, b, RATE_TXT[idx], g_cfg.report_rate == idx, hot);
            }
        }
        else if (id >= ID_DPI && id < ID_DPI + 6) {
            wchar_t t[8];
            swprintf_s(t, 8, L"%d", id - ID_DPI + 1);
            draw_btn(dc, b, t, g_cfg.dpi_index == id - ID_DPI, hot);
        }
        else if (id >= ID_LOD && id < ID_LOD + 2)
            draw_btn(dc, b, (id - ID_LOD) ? L"2mm" : L"1mm", g_cfg.lod_value == id - ID_LOD + 1, hot);
        else if (id >= ID_SCROLL && id < ID_SCROLL + 2)
            draw_btn(dc, b, (id - ID_SCROLL) ? L"\u53CD\u5411" : L"\u6B63\u5411",
                     g_cfg.scroll_flag == id - ID_SCROLL, hot);
        else if (id >= ID_ACT && id < ID_ACT + 2) {
            /* 恢复出厂是破坏性操作，单独配色；「从鼠标重读」离线时仍可用于重试连接 */
            BOOL danger = (id == ID_ACT + 1);
            COLORREF bg = hot ? (danger ? RGB(0x3A,0x23,0x23) : C_BTNHV) : C_BTNBG;
            COLORREF ln = danger ? RGB(0x5E,0x34,0x34) : C_LINE;
            COLORREF fg = danger ? RGB(0xE2,0x8C,0x8C) : C_TXT;
            if (danger && (!g_online || !g_cfgValid)) {
                fg = RGB(0x55,0x5A,0x63); ln = C_LINE; bg = hot ? C_BTNHV : C_BTNBG;
            }
            fill_round(dc, b->rc, S(8), bg, ln);
            text_at(dc, b->rc.left, b->rc.top, b->rc.right - b->rc.left,
                    b->rc.bottom - b->rc.top, ACT_TXT[id - ID_ACT], fg, g_fontB,
                    DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
    }

    /* ===== 状态栏 ===== */
    text_at(dc, S(x0), S(442), S(iw), S(24), g_status,
            (GetTickCount64() - g_statusTick < 2600) ? C_TXT : C_DIM,
            g_fontS, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    BitBlt(dc0, 0, 0, rcC.right, rcC.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);
}

/* ---------- 业务 ---------- */

static void set_status(const wchar_t *s)
{
    wcscpy_s(g_status, 128, s);
    g_statusTick = GetTickCount64();
    if (g_hwnd) {
        KillTimer(g_hwnd, 2);
        SetTimer(g_hwnd, 2, 2600, NULL);
        InvalidateRect(g_hwnd, NULL, FALSE);
    }
}

static void set_status_once(const wchar_t *s)
{
    if (wcscmp(g_status, s) == 0) return;
    set_status(s);
}

static void sync_edits(void)
{
    wchar_t b[16];
    for (int i = 0; i < 6; i++) {
        if (!g_edDpi[i]) continue;
        swprintf_s(b, 16, L"%d", g_cfg.dpi[i]);
        SetWindowTextW(g_edDpi[i], b);
        InvalidateRect(g_edDpi[i], NULL, TRUE);
    }
}

static void pull_edits(void)
{
    wchar_t b[32];
    for (int i = 0; i < 6; i++) {
        if (!g_edDpi[i]) continue;
        GetWindowTextW(g_edDpi[i], b, 32);
        int v = _wtoi(b);
        if (v < DPI_MIN) v = DPI_MIN;
        if (v > DPI_MAX) v = DPI_MAX;
        g_cfg.dpi[i] = (WORD)v;
    }
}

static BOOL device_ready(void)
{
    if (!g_online) {
        set_status(L"设备未连接，改动未保存。");
        return FALSE;
    }
    if (!g_cfgValid) {
        set_status(L"配置尚未读取成功，改动未保存。");
        return FALSE;
    }
    return TRUE;
}

/* 即时生效：改完立刻提交给工作线程写入鼠标 */
static void apply_now(void)
{
    if (!device_ready()) return;
    UINT seq = ++g_writeSeq;
    if (!post_request(OP_WRITE, &g_cfg, seq)) {
        set_status(L"操作队列已满，请稍后重试。");
        return;
    }
    set_status(L"正在写入…");
}

/* 提交编辑框并立即写入 */
static void commit_edits(void)
{
    pull_edits();
    apply_now();
    sync_edits();
}

static void do_reload(void)
{
    if (!post_request(OP_RELOAD, NULL, g_writeSeq)) {
        set_status(L"操作队列已满，请稍后重试。");
        return;
    }
    set_status(L"正在从鼠标重读…");
}

static void do_default(void)
{
    if (!g_online || !g_cfgValid) {
        set_status(g_online ? L"配置尚未读取成功，无法恢复出厂设置。"
                            : L"设备未连接，无法恢复出厂设置。");
        return;
    }
    cfg_default(&g_cfg);
    sync_edits();
    apply_now();
}

/* 应用新读到的配置；重连时保留用户正在编辑、尚未提交的数值 */
static void apply_loaded_cfg(const OpResult *r, BOOL preserveDirtyFocus)
{
    int dirtyIdx = -1;
    wchar_t dirtyTxt[32] = {0};
    DWORD selStart = 0, selEnd = 0;

    if (preserveDirtyFocus) {
        HWND foc = GetFocus();
        if (foc) {
            for (int i = 0; i < 6; i++) {
                if (g_edDpi[i] == foc) {
                    wchar_t cur[32], oldb[16];
                    GetWindowTextW(foc, cur, 32);
                    swprintf_s(oldb, 16, L"%d", (int)g_cfg.dpi[i]);
                    if (wcscmp(cur, oldb) != 0) {
                        dirtyIdx = i;
                        wcscpy_s(dirtyTxt, 32, cur);
                        DWORD s1 = 0, s2 = 0;
                        SendMessageW(foc, EM_GETSEL, (WPARAM)&s1, (LPARAM)&s2);
                        selStart = s1; selEnd = s2;
                    }
                    break;
                }
            }
        }
    }

    g_cfg = r->cfg;
    sync_edits();
    if (dirtyIdx >= 0 && g_edDpi[dirtyIdx]) {
        SetWindowTextW(g_edDpi[dirtyIdx], dirtyTxt);
        SendMessageW(g_edDpi[dirtyIdx], EM_SETSEL, selStart, selEnd);
    }
}

static void handle_result(const OpResult *r)
{
    switch (r->op) {
    case OP_CONNECT:
        g_connecting = FALSE;
        if (r->cfgOk) {
            /* 已经有更新的重读结果先一步把界面恢复在线，忽略这个较旧的连接结果 */
            if (g_online && g_cfgValid) break;
            g_online = TRUE;
            g_cfgValid = TRUE;
            g_wireless = r->wireless;
            apply_loaded_cfg(r, TRUE);
            if (r->name[0]) wcscpy_s(g_name, 64, r->name);
            if (r->hasBatt) { g_batt = r->batt; g_charging = r->charging; }
            else { g_batt = -1; g_charging = FALSE; }
            set_status_once(L"已连接，配置已读取。");
            InvalidateRect(g_hwnd, NULL, FALSE);
        } else {
            BOOL wasOnline = g_online || g_cfgValid;
            g_online = FALSE;
            g_cfgValid = FALSE;
            g_batt = -1;
            g_charging = FALSE;
            if (r->opened) {
                set_status_once(L"已连接，但读取配置失败，稍后重试…");
                if (wasOnline) InvalidateRect(g_hwnd, NULL, FALSE);
            } else {
                BOOL changed = wasOnline || (wcscmp(g_name, L"-") != 0);
                wcscpy_s(g_name, 64, L"-");
                set_status_once(L"未检测到鼠标。请插入接收器或开启鼠标。");
                if (changed) InvalidateRect(g_hwnd, NULL, FALSE);
            }
        }
        break;

    case OP_RELOAD:
        /* 重读请求发出后又发生了新的写入：不拿旧的读取成功结果覆盖界面；
           但旧的读取失败说明设备句柄已被关闭，仍需按断线处理 */
        if (r->seq != g_writeSeq && r->cfgOk) break;
        if (r->cfgOk) {
            g_online = TRUE;
            g_cfgValid = TRUE;
            g_wireless = r->wireless;
            apply_loaded_cfg(r, TRUE);
            if (r->name[0]) wcscpy_s(g_name, 64, r->name);
            if (r->hasBatt) { g_batt = r->batt; g_charging = r->charging; }
            else { g_batt = -1; g_charging = FALSE; }
            set_status(L"已从鼠标重新读取，改动已放弃。");
            InvalidateRect(g_hwnd, NULL, FALSE);
        } else {
            BOOL wasOnline = g_online || g_cfgValid;
            g_online = FALSE;
            g_cfgValid = FALSE;
            g_batt = -1;
            g_charging = FALSE;
            if (r->seq == g_writeSeq) sync_edits(); /* 放弃界面里尚未提交的文本 */
            if (r->opened) {
                set_status(L"读取失败，尝试重新连接…");
                request_connect();
            } else {
                wcscpy_s(g_name, 64, L"-");
                set_status(L"未检测到鼠标。请插入接收器或开启鼠标。");
                if (wasOnline) InvalidateRect(g_hwnd, NULL, FALSE);
            }
        }
        break;

    case OP_WRITE:
        if (r->seq == g_writeSeq) {
            if (r->ok) {
                SYSTEMTIME st;
                wchar_t t[96];
                GetLocalTime(&st);
                swprintf_s(t, 96, L"已生效  %02d:%02d:%02d",
                           st.wHour, st.wMinute, st.wSecond);
                set_status(t);
            } else {
                set_status(L"写入失败，请重插接收器后点「从鼠标重读」。");
            }
        }
        break;

    case OP_BATTERY:
        g_pollPending = FALSE;
        if (r->ok) {
            if (r->batt != g_batt || r->charging != g_charging) {
                g_batt = r->batt;
                g_charging = r->charging;
                InvalidateRect(g_hwnd, NULL, FALSE);
            }
        } else {
            g_online = FALSE;
            g_cfgValid = FALSE;
            g_batt = -1;
            g_charging = FALSE;
            set_status(L"设备无响应，正在重新连接…");
            InvalidateRect(g_hwnd, NULL, FALSE);
            request_connect();
        }
        break;
    }
}

static int hit_test(int x, int y)
{
    for (int i = 0; i < g_nbtn; i++) {
        if (x >= g_btn[i].rc.left && x < g_btn[i].rc.right &&
            y >= g_btn[i].rc.top  && y < g_btn[i].rc.bottom) return i;
    }
    return -1;
}

/* ============================ 窗口过程 ============================ */

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE:
        g_hwnd = hwnd;
        g_dpi = (int)GetDpiForWindow(hwnd);
        if (g_dpi < 96) g_dpi = 96;
        set_fonts();
        {
            for (int i = 0; i < 6; i++) {
                g_edDpi[i] = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE |
                                             ES_NUMBER | ES_CENTER | ES_AUTOHSCROLL,
                                             0, 0, 10, 10, hwnd, (HMENU)(INT_PTR)(2000 + i),
                                             GetModuleHandleW(NULL), NULL);
                SendMessageW(g_edDpi[i], WM_SETFONT, (WPARAM)g_fontNum, TRUE);
                SendMessageW(g_edDpi[i], EM_SETLIMITTEXT, 6, 0);
            }
            if (!g_oldEditProc)
                g_oldEditProc = (WNDPROC)SetWindowLongPtrW(g_edDpi[0], GWLP_WNDPROC, (LONG_PTR)EditProc);
            for (int i = 1; i < 6; i++)
                SetWindowLongPtrW(g_edDpi[i], GWLP_WNDPROC, (LONG_PTR)EditProc);
        }
        layout();
        sync_edits();
        start_worker();
        SetTimer(hwnd, 1, 3000, NULL);
        return 0;

    case WM_APP_RESULT: {
        OpResult *r = (OpResult *)lp;
        if (r) {
            handle_result(r);
            free(r);
        }
        return 0;
    }

    case WM_SIZE:
        layout();
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;

    case WM_DPICHANGED: {
        g_dpi = HIWORD(wp);
        if (g_dpi < 96) g_dpi = 96;
        set_fonts();
        for (int i = 0; i < 6; i++)
            if (g_edDpi[i]) SendMessageW(g_edDpi[i], WM_SETFONT, (WPARAM)g_fontNum, TRUE);
        RECT *pr = (RECT *)lp;
        SetWindowPos(hwnd, NULL, pr->left, pr->top,
                     pr->right - pr->left, pr->bottom - pr->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        layout();
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    }

    case WM_CTLCOLOREDIT: {
        HDC dc = (HDC)wp;
        HWND hc = (HWND)lp;
        BOOL sel = FALSE;
        for (int i = 0; i < 6; i++)
            if (g_edDpi[i] == hc) { sel = ((int)g_cfg.dpi_index == i); break; }

        /* 当前生效档的数值框跟着档位按钮一起高亮，建立视觉关联 */
        /* EDIT 本体比视觉框小一圈并垂直居中；背景与父窗口画的框同色，边界看不出来 */
        SetBkColor(dc, sel ? C_SELIN : C_EDBG);
        SetTextColor(dc, sel ? RGB(0xA8,0xC8,0xFF) : C_TXT);
        static HBRUSH sb1, sb2;
        if (!sb1) sb1 = CreateSolidBrush(C_EDBG);
        if (!sb2) sb2 = CreateSolidBrush(C_SELIN);
        return (LRESULT)(sel ? sb2 : sb1);
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        paint(dc);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_MOUSEMOVE: {
        int i = hit_test(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        if (i != g_hover) {
            g_hover = i;
            InvalidateRect(hwnd, NULL, FALSE);
            TRACKMOUSEEVENT t = { sizeof(t), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&t);
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        if (g_hover != -1) { g_hover = -1; InvalidateRect(hwnd, NULL, FALSE); }
        return 0;

    case WM_LBUTTONDOWN: {
        int i = hit_test(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        g_press = i;
        /* 点「从鼠标重读」时先不动焦点：等松开且确实点在按钮上时再抑制提交，
           避免按住后拖出按钮取消点击时把编辑内容变成没焦点也没提交的状态。 */
        if (i >= 0 && g_btn[i].id == ID_ACT + 0) return 0;
        SetFocus(hwnd);            /* 让编辑框失焦并提交 */
        return 0;
    }

    case WM_LBUTTONUP: {
        int i = hit_test(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        if (i >= 0 && i == g_press) {
            int id = g_btn[i].id;
            if (id == ID_ACT + 0) {
                if (GetFocus() != hwnd) {
                    g_suppressCommit = TRUE;
                    SetFocus(hwnd);
                    g_suppressCommit = FALSE;
                }
                do_reload();
            } else if (id == ID_ACT + 1) {
                do_default();
            } else if (id >= ID_RATE && id < ID_RATE + 4) {
                if (!device_ready()) { /* 状态栏已提示 */ }
                else if (!g_wireless) set_status(L"有线模式固定 1000Hz，无需修改回报率。");
                else {
                    g_cfg.report_rate = (BYTE)(id - ID_RATE);
                    apply_now();
                }
            } else if (id >= ID_DPI && id < ID_DPI + 6) {
                if (device_ready()) {
                    g_cfg.dpi_index = (BYTE)(id - ID_DPI);
                    for (int k = 0; k < 6; k++)
                        if (g_edDpi[k]) InvalidateRect(g_edDpi[k], NULL, TRUE);
                    apply_now();
                }
            } else if (id >= ID_LOD && id < ID_LOD + 2) {
                if (device_ready()) {
                    g_cfg.lod_value = (BYTE)(id - ID_LOD + 1);
                    apply_now();
                }
            } else if (id >= ID_SCROLL && id < ID_SCROLL + 2) {
                if (device_ready()) {
                    g_cfg.scroll_flag = (BYTE)(id - ID_SCROLL);
                    apply_now();
                }
            }
        }
        g_press = -1;
        return 0;
    }

    case WM_TIMER: {
        if (wp == 2) {
            KillTimer(hwnd, 2);
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;
        }
        if (wp != 1) break;
        if (!g_online || !g_cfgValid) {
            request_connect();
        } else if (!g_pollPending) {
            if (post_request(OP_BATTERY, NULL, 0)) g_pollPending = TRUE;
        }
        return 0;
    }

    case WM_DESTROY:
        KillTimer(hwnd, 1);
        KillTimer(hwnd, 2);
        stop_worker();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

/* 处理子 EDIT 的回车：把焦点还给主窗口 */
static LRESULT CALLBACK EditProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_KEYDOWN && w == VK_RETURN) {
        commit_edits();            /* 回车 = 立刻生效 */
        g_suppressCommit = TRUE;   /* SetFocus 引起的失焦不要重复写一次 */
        SetFocus(GetParent(h));
        g_suppressCommit = FALSE;
        return 0;
    }
    if (m == WM_KEYDOWN && w == VK_TAB) {
        for (int i = 0; i < 6; i++) {
            if (g_edDpi[i] == h) {
                commit_edits();
                g_suppressCommit = TRUE;
                SetFocus(g_edDpi[(i + 1) % 6]);
                g_suppressCommit = FALSE;
                return 0;
            }
        }
        return 0;
    }
    if (m == WM_KILLFOCUS) {
        if (!g_suppressCommit) commit_edits();
        /* 继续往下传，保留 EDIT 自身的失焦处理 */
    }
    if (m == WM_CHAR && (w == 0x0D || w == 0x0A || w == L'\t')) return 0;
    return CallWindowProcW(g_oldEditProc, h, m, w, l);
}

int WINAPI wWinMain(_In_ HINSTANCE hi, _In_opt_ HINSTANCE hp,
                    _In_ LPWSTR cmd, _In_ int show)
{
    WNDCLASSEXW wc = { sizeof(wc) };
    MSG msg;
    HICON icon;

    (void)hp; (void)cmd;

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    cfg_default(&g_cfg);

    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hi;
    wc.hCursor       = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = NULL;
    wc.lpszClassName = WND_CLASS;
    icon = LoadIconW(hi, MAKEINTRESOURCEW(1));
    if (!icon) icon = LoadIconW(NULL, IDI_APPLICATION);
    wc.hIcon = icon; wc.hIconSm = icon;
    RegisterClassExW(&wc);

    int dpi = 96;
    { HDC s = GetDC(NULL); dpi = GetDeviceCaps(s, LOGPIXELSX); ReleaseDC(NULL, s); }

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    RECT wr = { 0, 0, MulDiv(560, dpi, 96), MulDiv(480, dpi, 96) };
    AdjustWindowRectExForDpi(&wr, style, FALSE, 0, dpi);
    int ww = wr.right - wr.left;
    int wh = wr.bottom - wr.top;
    int sx = 0, sy = 0;
    {
        MONITORINFO mi = { sizeof(mi) };
        POINT pt = { 0, 0 };
        HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
        if (GetMonitorInfoW(mon, &mi)) {
            sx = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - ww) / 2;
            sy = mi.rcWork.top  + ((mi.rcWork.bottom - mi.rcWork.top) - wh) / 2;
        }
    }

    g_hwnd = CreateWindowExW(0, WND_CLASS, APP_TITLE, style,
                             sx < 0 ? 0 : sx, sy < 0 ? 0 : sy, ww, wh,
                             NULL, NULL, hi, NULL);
    if (!g_hwnd) return 1;

    {   /* Windows 10/11 深色标题栏 */
        BOOL dark = TRUE;
        typedef HRESULT (WINAPI *PFN_DWM)(HWND, DWORD, LPCVOID, DWORD);
        HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
        if (dwm) {
            PFN_DWM f = (PFN_DWM)GetProcAddress(dwm, "DwmSetWindowAttribute");
            if (f) {
                f(g_hwnd, 20, &dark, sizeof(dark));   /* DWMWA_USE_IMMERSIVE_DARK_MODE */
                f(g_hwnd, 19, &dark, sizeof(dark));   /* 旧版本号 */
            }
        }
    }

    ShowWindow(g_hwnd, show);
    UpdateWindow(g_hwnd);

    /* 不要用 IsDialogMessage：(子)编辑框里的回车会被当成对话框默认按钮吞掉 */
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
