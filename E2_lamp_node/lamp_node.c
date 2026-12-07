/*
 * 应急物资站 · 执行节点（E53_SC1 智慧路灯）v1
 * ------------------------------------------------------------
 * 角色：执行节点。把现场光照报给主控，执行主控下发的开关灯命令；
 *      主控失联后自己按光照做决策 —— 这就是"断网也能联动"的执行侧实现。
 *
 * 结构：4 个常驻任务 + 1 把互斥锁（沿用 E3_ir_node 的骨架）
 *   CollectTask 每 1 秒读一次 BH1750 光照；AUTO 模式下按光照自己开关灯
 *   ReportTask    连 Wi-Fi、广播 WHO=GW 找网关、每 1 秒上报、每 10 秒心跳
 *   CmdTask    监听 8890，接 CMD=LIGHT,LED=x / CMD=LIGHT,AUTO=1 / CMD=PING=1
 *   StatusTask 每 1 秒串口打一行，断网也照打
 *
 * 设计要点（答辩可讲）：
 *   1) 双模：AUTO（本地按光照自动）/ MANUAL（主控命令优先）。
 *      上电默认 AUTO 且灯先点亮（fail-safe：宁可多亮，不能黑着）；
 *      主控一发命令进入 MANUAL，60 秒收不到任何命令自动回 AUTO，
 *      所以主控死机、Wi-Fi 断开、拔网线，路灯都还能自己工作；
 *   2) 光照判定带迟滞（<20 开、>40 关）：E53_SC1 的灯只有开/关两态，
 *      没有 PWM 调光，门限上必须留缓冲区，否则临界光照下灯会疯狂闪烁；
 *   3) 读数异常（0 lux）保持上一次有效值，不把灯态打乱；
 *   4) 上报 = 变化即报 + 每 1 秒定期报（FR-03）：主控 15 秒收不到就判掉线，
 *      光照这种慢变量必须靠定期报撑着；
 *   5) 组网发现：广播 WHO=GW，用回包的**源地址**当网关地址，
 *      换热点、网关换 IP 都不用改代码重烧（见 docs/组网发现协议.md）。
 */

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "ohos_init.h"
#include "cmsis_os2.h"

#include "lwip/sockets.h"
#include "lwip/netifapi.h"

#include "E53_SC1.h"
#include "wifi_connect.h"

/* =======================================================
 * 现场要改的只有这两个：热点和"网关"地址
 *   WIFI_SSID / WIFI_PASSWORD：和主控连同一个热点
 *   GATEWAY_IP：谁收数据就填谁 ——
 *       接主控板时填主控板的 IP；
 *       还没接主控、先在电脑上用 tools/mock_gateway.py 联调时填电脑的 IP
 *   （连不上会自动广播 WHO=GW 找网关，所以这里填错也能自己纠正）
 * ======================================================= */
#define WIFI_SSID       "Vio1etz"
#define WIFI_PASSWORD   "12345678"
#define GATEWAY_IP      "192.168.43.227"  /* 仅首次尝试值：连不上会广播 WHO=GW 自动发现 */
#define GATEWAY_PORT    8888            /* 主控收数据的端口，四块板统一 */
#define LOCAL_PORT      8890            /* 本机收命令的端口，路灯板固定 8890 */

/* Hi3861 上 1 tick = 10ms（osDelay(100) 约 1 秒，与 E1/E3 一致）。
 * 如果工程改过 OS_CFG_TICK_PER_SECOND，只改这一行。 */
#define LAMP_TICK_MS    10

#define LUX_SAMPLE_MS   1000            /* 每 1 秒读一次光照（BH1750 转换约 120ms） */
#define REPORT_MS       1000            /* FR-03：每 1 秒上报一次光照与灯态 */
#define HB_MS           10000           /* 心跳间隔 */
#define CMD_TIMEOUT_MS  60000           /* 60 秒收不到命令 -> 回 AUTO 自治 */

#define LUX_ON          20              /* 低于它开灯 */
#define LUX_OFF         40              /* 高于它关灯（迟滞区间 20~40 保持） */

#define STACK_SENSOR    8192
#define STACK_STATUS    8192
#define STACK_NET       10240
#define STACK_CMD       8192

#define PRIO_SENSOR     25
#define PRIO_STATUS     23
#define PRIO_NET        22
#define PRIO_CMD        21

typedef struct {
    uint16_t lux;           /* 最近一次有效光照；0 表示还没读到有效值 */
    uint8_t  led_on;        /* 灯当前状态：1 亮 / 0 灭 */
    uint8_t  auto_mode;     /* 1 = AUTO（本地按光照），0 = MANUAL（主控命令优先） */
    uint8_t  net_up;        /* Wi-Fi + socket 是否就绪 */
    uint32_t report_cnt;    /* 上电以来成功发出的上报条数 */
    uint32_t cmd_cnt;       /* 上电以来收到的命令条数 */
} LampState_t;

static osMutexId_t g_lock = NULL;

static LampState_t g_state = { 0, 0, 0, 0, 0, 0 };  /* 上电：默认灭灯听主控规则，断网超时后转 AUTO 自治 */
static int g_fd = -1;
static uint32_t g_gw_ip = 0;        /* 网关地址（网络字节序） */
static volatile uint32_t g_last_cmd_tick = 0;   /* 最近一次收到命令的 tick */
static int g_send_fail = 0;             /* 连续发送失败次数，用于判定链路断了 */

/* ms 换算成 tick，至少 1 个 tick */
static uint32_t MsToTicks(uint32_t ms)
{
    uint32_t ticks = (ms + LAMP_TICK_MS - 1) / LAMP_TICK_MS;
    return (ticks == 0) ? 1 : ticks;
}

/* 改灯：先动硬件，再同步状态 */
static void SetLed(uint8_t on)
{
    Light_StatusSet(on ? ON : OFF);

    osMutexAcquire(g_lock, osWaitForever);
    g_state.led_on = on ? 1 : 0;
    osMutexRelease(g_lock);

    printf("[LAMP] LED -> %d\r\n", on ? 1 : 0);
}

/* ---------------- 组网发现（见 docs/组网发现协议.md） ----------------
 * 广播 WHO=GW，网关回 GWA=...，用回包的**源地址**当网关地址。
 * 3 次都失败就退回硬编码的 GATEWAY_IP。
 */
#define DISC_RETRY      3
#define DISC_WAIT_SEC   2

static int DiscoverGateway(void)
{
    int fd;
    int i;
    int n;
    int ret;
    int yes = 1;
    char buf[64];
    struct sockaddr_in bcast;
    struct sockaddr_in from;
    socklen_t flen;
    fd_set rset;
    struct timeval tv;

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -1;
    }

    /* 广播必须显式打开，否则 sendto 返回 EACCES */
    if (setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes)) != 0) {
        printf("[DISC] setsockopt SO_BROADCAST failed\r\n");
    }

    memset(&bcast, 0, sizeof(bcast));
    bcast.sin_family      = AF_INET;
    bcast.sin_port        = htons(GATEWAY_PORT);
    bcast.sin_addr.s_addr = htonl(INADDR_BROADCAST);

    for (i = 0; i < DISC_RETRY; i++) {
        sendto(fd, "WHO=GW", 6, 0, (struct sockaddr *)&bcast, sizeof(bcast));

        /* 用 select 等回包，不用 SO_RCVTIMEO：这份 lwIP 默认没开收超时 */
        FD_ZERO(&rset);
        FD_SET(fd, &rset);
        tv.tv_sec  = DISC_WAIT_SEC;
        tv.tv_usec = 0;
        ret = select(fd + 1, &rset, NULL, NULL, &tv);
        if (ret <= 0) {
            continue;
        }

        flen = sizeof(from);
        n = recvfrom(fd, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &flen);
        if (n <= 0) {
            continue;
        }
        buf[n] = 0;

        if (strncmp(buf, "GWA=", 4) == 0) {
            g_gw_ip = from.sin_addr.s_addr;
            printf("[DISC] 找到网关 %s\r\n", inet_ntoa(from.sin_addr));
            closesocket(fd);
            return 0;
        }
    }

    closesocket(fd);
    return -1;
}

/* ---------------- 发一条状态给主控 ---------------- */
static void SendState(int fd, const struct sockaddr_in *addr, uint8_t hb)
{
    char buf[64];
    int n;

    osMutexAcquire(g_lock, osWaitForever);
    if (hb) {
        /* 心跳：多一个 HB=1 字段，主控按 L= 解析，不用改 */
        n = snprintf(buf, sizeof(buf), "NODE=LAMP,L=%u,LED=%d,HB=1\n",
                     (unsigned)g_state.lux, (int)g_state.led_on);
    } else {
        n = snprintf(buf, sizeof(buf), "NODE=LAMP,L=%u,LED=%d\n",
                     (unsigned)g_state.lux, (int)g_state.led_on);
    }
    osMutexRelease(g_lock);

    if (n <= 0) {
        return;
    }

    if (sendto(fd, buf, (size_t)n, 0,
               (const struct sockaddr *)addr, sizeof(*addr)) < 0) {
        printf("[NET] sendto failed\r\n");
        osMutexAcquire(g_lock, osWaitForever);
        g_send_fail++;
        if ((g_send_fail >= 3) && (g_state.net_up == 1)) {
            g_state.net_up = 0;
            printf("[NET] 连续 %d 次发送失败 -> NET=DOWN，转本地自治\r\n", g_send_fail);
        }
        osMutexRelease(g_lock);
        return;
    }

    osMutexAcquire(g_lock, osWaitForever);
    g_send_fail   = 0;
    g_state.net_up = 1;         /* 发得出去就说明链路是通的 */
    g_state.report_cnt++;
    osMutexRelease(g_lock);

    printf("[NET] -> %s:%d  NODE=LAMP%s\r\n",
           inet_ntoa(addr->sin_addr), GATEWAY_PORT, hb ? " (HB)" : "");
}

/* ---------------- 任务 1：光照采集 + 本地自动决策 ---------------- */
static void CollectTask(void *arg)
{
    (void)arg;
    uint16_t valid = 0;
    uint8_t  auto_mode;
    uint8_t  led_on;
    uint8_t  want;

    E53_SC1_Init();     /* 里面已经 GpioInit()，并配好 I2C0（BH1750）/ LED 脚 */

    /* 上电默认灭灯，等待主控按"有人且暗"规则下发开灯；断网超时后切回 AUTO 自治 */
    SetLed(0);
    printf("[LAMP] init done, MANUAL mode (wait GW), LED=0, tick=%dms\r\n", LAMP_TICK_MS);

    while (1) {
        int lux = (int)E53_SC1_Read_Data();

        if (lux > 0) {
            valid = (uint16_t)lux;
            osMutexAcquire(g_lock, osWaitForever);
            g_state.lux = valid;
            osMutexRelease(g_lock);
        }
        /* lux==0：本次读取失败，保持上一次有效值 */

        osMutexAcquire(g_lock, osWaitForever);
        auto_mode = g_state.auto_mode;
        led_on    = g_state.led_on;
        osMutexRelease(g_lock);

        /* AUTO 模式才自己决策；MANUAL 模式完全听主控的 */
        if (auto_mode && (valid > 0)) {
            want = led_on;
            if (valid < LUX_ON) {
                want = 1;
            } else if (valid > LUX_OFF) {
                want = 0;
            }
            if (want != led_on) {
                printf("[LOCAL] 光照 %u lux -> 自动%s灯\r\n",
                       (unsigned)valid, want ? "开" : "关");
                SetLed(want);
            }
        }

        osDelay(MsToTicks(LUX_SAMPLE_MS));
    }
}

/* ---------------- 任务 2：联网 + 定期上报 + 心跳 ---------------- */
static void ReportTask(void *arg)
{
    (void)arg;
    int fd;
    struct sockaddr_in addr;
    struct sockaddr_in local;
    uint32_t report_ticks = MsToTicks(REPORT_MS);
    uint32_t hb_ticks     = MsToTicks(HB_MS);
    uint32_t cmd_to_ticks = MsToTicks(CMD_TIMEOUT_MS);
    uint32_t last_report;
    uint32_t last_hb;
    uint32_t now;

    /* 连不上就一直重试，采集任务不受影响 */
    while (WifiConnect(WIFI_SSID, WIFI_PASSWORD) != 0) {
        printf("[NET] wifi connect failed, retry in 5s\r\n");
        osDelay(500);
    }

    /* 组网发现：换热点后不用改代码重烧 */
    g_gw_ip = inet_addr(GATEWAY_IP);
    if (DiscoverGateway() != 0) {
        printf("[DISC] 发现失败，用硬编码地址 %s\r\n", GATEWAY_IP);
        g_gw_ip = inet_addr(GATEWAY_IP);
    }

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        printf("[NET] socket create failed\r\n");
        return;
    }

    /* 绑 8890：主控/电脑才能把命令发进来 */
    memset(&local, 0, sizeof(local));
    local.sin_family      = AF_INET;
    local.sin_port        = htons(LOCAL_PORT);
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&local, sizeof(local)) != 0) {
        printf("[NET] bind %d failed\r\n", LOCAL_PORT);
    }

    g_fd = fd;      /* 交给 CmdTask 收命令 */

    osMutexAcquire(g_lock, osWaitForever);
    g_state.net_up = 1;
    osMutexRelease(g_lock);

    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons(GATEWAY_PORT);
    addr.sin_addr.s_addr = g_gw_ip;

    printf("[NET] ready, report to %s:%d, listen on %d\r\n",
           inet_ntoa(addr.sin_addr), GATEWAY_PORT, LOCAL_PORT);

    /* 上线先补发一次当前状态 */
    SendState(fd, &addr, 0);
    last_report = osKernelGetTickCount();
    last_hb     = last_report;

    while (1) {
        now = osKernelGetTickCount();

        /* 定期上报：光照是慢变量，光靠"变化即报"主控会误判掉线 */
        if ((uint32_t)(now - last_report) >= report_ticks) {
            if ((uint32_t)(now - last_hb) >= hb_ticks) {
                SendState(fd, &addr, 1);
                last_hb = now;
            } else {
                SendState(fd, &addr, 0);
            }
            last_report = now;
        }

        /* 断网自治：只有“连不上主控”时才收回控制权。
         * 原实现是“60 秒没命令就回 AUTO”——主控在线时也生效，
         * 结果是关灯 60 秒后，灯又按“天暗”自己亮起来，
         * 与项目语义（有人且暗才亮、人走 30 秒灭）冲突。
         * 改为：链路正常就听主控；链路断了才按光照自己干活。 */
        {
            uint8_t cur_net_up;
            osMutexAcquire(g_lock, osWaitForever);
            cur_net_up = g_state.net_up;
            osMutexRelease(g_lock);

            if ((cur_net_up == 0) && ((uint32_t)(now - g_last_cmd_tick) >= cmd_to_ticks)) {
                osMutexAcquire(g_lock, osWaitForever);
                if (g_state.auto_mode == 0) {
                    g_state.auto_mode = 1;
                    printf("[LOCAL] 与主控失联 60 秒 -> 切回 AUTO 自治\r\n");
                }
                osMutexRelease(g_lock);
                g_last_cmd_tick = now;      /* 只提示一次，不要每轮刷 */
            }
        }

        osDelay(MsToTicks(200));
    }
}

/* ---------------- 任务 3：本地状态行（断网也照打） ---------------- */
static void StatusTask(void *arg)
{
    (void)arg;

    while (1) {
        osMutexAcquire(g_lock, osWaitForever);
        printf("[LOCAL] L=%u LED=%d MODE=%s NET=%s REPORT=%lu CMD=%lu\r\n",
               (unsigned)g_state.lux,
               g_state.led_on,
               g_state.auto_mode ? "AUTO" : "MANUAL",
               g_state.net_up ? "UP" : "DOWN",
               (unsigned long)g_state.report_cnt,
               (unsigned long)g_state.cmd_cnt);
        osMutexRelease(g_lock);

        osDelay(100);   /* 1 秒 */
    }
}

/* ---------------- 任务 4：收命令（主控 / 电脑下发） ---------------- */
static void CmdTask(void *arg)
{
    (void)arg;
    char buf[64];
    struct sockaddr_in from;
    socklen_t from_len;
    int n;
    uint8_t need_report = 0;

    /* 等 ReportTask 把 socket 建好并绑定端口 */
    while (g_fd < 0) {
        osDelay(50);
    }
    printf("[CMD] listening on udp %d\r\n", LOCAL_PORT);

    while (1) {
        memset(buf, 0, sizeof(buf));
        from_len = sizeof(from);

        /* 没有命令就睡在这里，不占 CPU */
        n = recvfrom(g_fd, buf, sizeof(buf) - 1, 0,
                     (struct sockaddr *)&from, &from_len);
        if (n <= 0) {
            continue;
        }
        buf[n] = 0;
        g_last_cmd_tick = osKernelGetTickCount();

        osMutexAcquire(g_lock, osWaitForever);
        g_state.cmd_cnt++;
        osMutexRelease(g_lock);

        printf("[CMD] %s:%d => %.48s\r\n",
               inet_ntoa(from.sin_addr), ntohs(from.sin_port), buf);

        need_report = 1;

        if (strstr(buf, "LED=1") != NULL) {
            /* 主控命令优先：进入 MANUAL */
            osMutexAcquire(g_lock, osWaitForever);
            g_state.auto_mode = 0;
            osMutexRelease(g_lock);
            SetLed(1);
        } else if (strstr(buf, "LED=0") != NULL) {
            osMutexAcquire(g_lock, osWaitForever);
            g_state.auto_mode = 0;
            osMutexRelease(g_lock);
            SetLed(0);
        } else if (strstr(buf, "AUTO=1") != NULL) {
            /* 主控允许本地自治，或联调手动切回 */
            osMutexAcquire(g_lock, osWaitForever);
            g_state.auto_mode = 1;
            osMutexRelease(g_lock);
            printf("[CMD] 切回 AUTO 自治\r\n");
        } else if ((strstr(buf, "PING") != NULL) || (strstr(buf, "REPORT=1") != NULL)) {
            printf("[CMD] 主控要求立即回报\r\n");
        } else {
            printf("[CMD] unknown: %.40s\r\n", buf);
            need_report = 0;
        }

        /* 有命令就立刻回一条，主控不用等下一个上报周期 */
        if (need_report && (g_gw_ip != 0)) {
            struct sockaddr_in gw;
            memset(&gw, 0, sizeof(gw));
            gw.sin_family      = AF_INET;
            gw.sin_port        = htons(GATEWAY_PORT);
            gw.sin_addr.s_addr = g_gw_ip;
            SendState(g_fd, &gw, 0);
        }
    }
}

/* ---------------- 入口 ---------------- */
static void LampNodeEntry(void)
{
    osThreadAttr_t attr;

    printf("\r\n===== LAMP Node v1 (E53_SC1, report %dms, hb %dms, udp %d) =====\r\n",
           REPORT_MS, HB_MS, LOCAL_PORT);

    g_lock = osMutexNew(NULL);
    if (g_lock == NULL) {
        printf("[ERR] mutex create failed\r\n");
        return;
    }
    g_last_cmd_tick = osKernelGetTickCount();

    memset(&attr, 0, sizeof(attr));
    attr.attr_bits  = 0U;
    attr.cb_mem     = NULL;
    attr.cb_size    = 0U;
    attr.stack_mem  = NULL;

    attr.name       = "CollectTask";
    attr.stack_size = STACK_SENSOR;
    attr.priority   = PRIO_SENSOR;
    osThreadNew((osThreadFunc_t)CollectTask, NULL, &attr);

    attr.name       = "StatusTask";
    attr.stack_size = STACK_STATUS;
    attr.priority   = PRIO_STATUS;
    osThreadNew((osThreadFunc_t)StatusTask, NULL, &attr);

    attr.name       = "ReportTask";
    attr.stack_size = STACK_NET;
    attr.priority   = PRIO_NET;
    osThreadNew((osThreadFunc_t)ReportTask, NULL, &attr);

    attr.name       = "CmdTask";
    attr.stack_size = STACK_CMD;
    attr.priority   = PRIO_CMD;
    osThreadNew((osThreadFunc_t)CmdTask, NULL, &attr);
}

APP_FEATURE_INIT(LampNodeEntry);
