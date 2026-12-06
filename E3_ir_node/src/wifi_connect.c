/*
 * Copyright (c) 2020 Nanjing Xiaoxiongpai Intelligent Technology Co., Ltd.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *    http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * Wi-Fi 连接（STA 模式）
 * ------------------------------------------------------------
 * 取自小熊派官方例程，几处改动（接口不变）：
 *   1) 官方版扫不到指定热点时会 while(1) 死等，上层永远没法重试；
 *      这里改成返回错误码，交给 NetTask 每 5 秒重连一次。
 *   2) 初始化只做一次（WifiEnsureReady），重试不再重复 EnableWifi——
 *      否则 Wi-Fi 已开时 EnableWifi 返回失败，之后就再也不扫描了（实测缺陷 D-02）。
 *   3) 连接不再依赖扫描结果：第一次 AddDeviceConfig 登记 SSID/密码拿到 netId，
 *      之后重试直接 ConnectTo。原因见下：
 *
 * 实测缺陷 D-03（2026-12-06）：长时间反复 Scan() 后，SDK 的 GetScanInfoList
 * 会一直返回缓存的旧列表（热点开着、电脑能看到 100% 信号，板子十几轮返回同一组
 * AP、RSSI 一个数都不变），只有复位才恢复。改成"登记 + 直连"后，扫描只在第一次
 * 做一遍用于打印现场环境，不再参与连接判断，绕开了这个缓存问题。
 *
 * 返回码：0 成功，-1 使能失败，-4 连接失败，-5 DHCP 超时。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lwip/netif.h"
#include "lwip/netifapi.h"
#include "lwip/ip4_addr.h"
#include "lwip/api_shell.h"

#include "cmsis_os2.h"
#include "hos_types.h"
#include "wifi_device.h"
#include "wifiiot_errno.h"
#include "ohos_init.h"

#define DEF_TIMEOUT         15      /* 等扫描/连接结果，最多 15 秒 */
#define DHCP_TIMEOUT_TICKS  100     /* DHCP 最多等 100 * 1 秒 */

#define SELECT_WIFI_SECURITYTYPE WIFI_SEC_TYPE_PSK
#define SELECT_WLAN_PORT         "wlan0"

static void WiFiInit(void);
static void WaitSacnResult(void);
static int WaitConnectResult(void);
static void OnWifiScanStateChangedHandler(int state, int size);
static void OnWifiConnectionChangedHandler(int state, WifiLinkedInfo *info);
static void OnHotspotStaJoinHandler(StationInfo *info);
static void OnHotspotStateChangedHandler(int state);
static void OnHotspotStaLeaveHandler(StationInfo *info);

static int g_staScanSuccess = 0;
static int g_connectSuccess = 0;
static int g_ssidCount = 0;
static WifiEvent g_wifiEventHandler = {0};
static WifiErrorCode g_error = WIFI_SUCCESS;
static int g_wifiReady = 0;
static int g_netId = -1;        /* 热点配置登记后返回的 id，重试时直接用它连接 */
static int g_scanned = 0;       /* 首次扫描只做一次，纯诊断 */
static int g_connected = 0;     /* 已经连上过：重试时不再 ConnectTo，只补 DHCP */

/* 首次尝试时扫一遍、打印周围热点，纯诊断，不参与连接判断。
 *
 * 2026-12-06 实测缺陷 D-03：长时间反复 Scan() 之后，SDK 的 GetScanInfoList
 * 会一直返回缓存的旧列表（热点明明开着、电脑能看到 100% 信号，板子连续十几轮
 * 返回同一组 AP、RSSI 不变）。所以连接不再依赖扫描结果，改成
 * "AddDeviceConfig 登记 + ConnectTo 直连"，扫描只留一次做现场排查。 */
static void WifiScanOnce(void)
{
    WifiScanInfo *info = NULL;
    unsigned int size = WIFI_SCAN_HOTSPOT_LIMIT;
    int i;

    g_staScanSuccess = 0;
    g_ssidCount = 0;
    Scan();
    WaitSacnResult();
    if (g_staScanSuccess != 1) {
        printf("[WIFI] 首次扫描超时，直接尝试连接\r\n");
        return;
    }

    info = malloc(sizeof(WifiScanInfo) * WIFI_SCAN_HOTSPOT_LIMIT);
    if (info == NULL) {
        return;
    }
    if (GetScanInfoList(info, &size) != WIFI_SUCCESS) {
        free(info);
        return;
    }

    printf("********************\r\n");
    for (i = 0; i < g_ssidCount; i++) {
        printf("no:%03d, ssid:%-30s, rssi:%5d\r\n", i + 1, info[i].ssid, info[i].rssi / 100);
    }
    printf("********************\r\n");

    free(info);
}

/* Wi-Fi 只初始化一次：注册事件 + 使能。
 *
 * 2026-12-06 上板实测的缺陷（D-02）：原代码每次重试都调 EnableWifi()，
 * 而 Wi-Fi 已经开着时它返回失败，函数直接 return，于是之后再也不会扫描——
 * 热点晚于板子上电出现的话，板子必须复位才能恢复。
 * 现在把初始化做成幂等的：只在第一次做，重试只重做“扫描 + 连接”。 */
static int WifiEnsureReady(void)
{
    if (g_wifiReady) {
        return 0;
    }

    WiFiInit();

    if (EnableWifi() != WIFI_SUCCESS) {
        if (IsWifiActive() == 0) {
            printf("EnableWifi failed, error = %d\r\n", g_error);
            return -1;
        }
        printf("[WIFI] EnableWifi 返回失败但已激活，继续\r\n");
    }

    if (IsWifiActive() == 0) {
        printf("Wifi station is not actived.\r\n");
        return -1;
    }

    g_wifiReady = 1;
    return 0;
}

int WifiConnect(const char *ssid, const char *psk)
{
    struct netif *netif = NULL;
    WifiDeviceConfig config = {0};
    int wait;

    if ((ssid == NULL) || (psk == NULL)) {
        return -1;
    }

    printf("<--System Init-->\r\n");
    if (WifiEnsureReady() != 0) {
        return -1;
    }

    /* 只扫一次，看看周围有什么（诊断）；连接本身不依赖扫描结果 */
    if (!g_scanned) {
        g_scanned = 1;
        WifiScanOnce();
    }

    /* 第一次登记热点配置；之后重试直接 ConnectTo，不再扫描 */
    if (g_netId < 0) {
        strncpy(config.ssid, ssid, sizeof(config.ssid) - 1);
        strncpy(config.preSharedKey, psk, sizeof(config.preSharedKey) - 1);
        config.securityType = SELECT_WIFI_SECURITYTYPE;

        if (AddDeviceConfig(&config, &g_netId) != WIFI_SUCCESS) {
            printf("[WIFI] add device config failed\r\n");
            g_netId = -1;
            return -4;
        }
        printf("[WIFI] 已登记热点 %s (netId=%d)\r\n", ssid, g_netId);
    }

    g_connectSuccess = 0;
    if (!g_connected) {
        if (ConnectTo(g_netId) != WIFI_SUCCESS) {
            printf("[WIFI] ConnectTo failed, retry later\r\n");
            return -4;
        }
        if (WaitConnectResult() != 1) {
            printf("[WIFI] connect timeout, retry later\r\n");
            return -4;
        }
        g_connected = 1;
        printf("WiFi connect succeed!\r\n");
    }

    netif = netifapi_netif_find(SELECT_WLAN_PORT);
    if (netif == NULL) {
        printf("[WIFI] find netif %s failed\r\n", SELECT_WLAN_PORT);
        return -5;
    }

    /* 启动 DHCP，最多等 10 秒 */
    dhcp_start(netif);
    printf("begain to dhcp\r\n");
    for (wait = 0; wait < DHCP_TIMEOUT_TICKS; wait++) {
        if (dhcp_is_bound(netif) == ERR_OK) {
            break;
        }
        osDelay(100);
    }
    if (wait >= DHCP_TIMEOUT_TICKS) {
        printf("[WIFI] dhcp timeout, retry later\r\n");
        return -5;
    }

    printf("<-- DHCP state:OK -->\r\n");
    netifapi_netif_common(netif, dhcp_clients_info_show, NULL);

    osDelay(10);
    return 0;
}

static void WiFiInit(void)
{
    g_wifiEventHandler.OnWifiScanStateChanged = OnWifiScanStateChangedHandler;
    g_wifiEventHandler.OnWifiConnectionChanged = OnWifiConnectionChangedHandler;
    g_wifiEventHandler.OnHotspotStaJoin = OnHotspotStaJoinHandler;
    g_wifiEventHandler.OnHotspotStaLeave = OnHotspotStaLeaveHandler;
    g_wifiEventHandler.OnHotspotStateChanged = OnHotspotStateChangedHandler;

    g_error = RegisterWifiEvent(&g_wifiEventHandler);
    if (g_error != WIFI_SUCCESS) {
        printf("register wifi event fail!\r\n");
    }
}

static void OnWifiScanStateChangedHandler(int state, int size)
{
    if (size > 0) {
        g_ssidCount = size;
        g_staScanSuccess = 1;
    }
    printf("callback function for wifi scan:%d, %d\r\n", state, size);
}

static void OnWifiConnectionChangedHandler(int state, WifiLinkedInfo *info)
{
    if (info == NULL) {
        printf("WifiConnectionChanged:info is null, stat is %d.\r\n", state);
        return;
    }

    if (state == WIFI_STATE_AVALIABLE) {
        g_connectSuccess = 1;
    } else {
        g_connectSuccess = 0;
    }
}

static void OnHotspotStaJoinHandler(StationInfo *info)
{
    (void)info;
    printf("STA join AP\r\n");
}

static void OnHotspotStaLeaveHandler(StationInfo *info)
{
    (void)info;
    printf("HotspotStaLeave\r\n");
}

static void OnHotspotStateChangedHandler(int state)
{
    printf("HotspotStateChanged:state is %d.\r\n", state);
}

/* 等扫描结果：最多 DEF_TIMEOUT 秒，不再无限等 */
static void WaitSacnResult(void)
{
    int scanTimeout = DEF_TIMEOUT;

    while (scanTimeout > 0) {
        osDelay(100);   /* 1 秒 */
        scanTimeout--;
        if (g_staScanSuccess == 1) {
            printf("WaitSacnResult:wait success[%d]s\r\n", DEF_TIMEOUT - scanTimeout);
            return;
        }
    }

    printf("WaitSacnResult:timeout!\r\n");
}

/* 等连接结果：最多 DEF_TIMEOUT 秒 */
static int WaitConnectResult(void)
{
    int connectTimeout = DEF_TIMEOUT;

    while (connectTimeout > 0) {
        osDelay(100);   /* 1 秒 */
        connectTimeout--;
        if (g_connectSuccess == 1) {
            printf("WaitConnectResult:wait success[%d]s\r\n", DEF_TIMEOUT - connectTimeout);
            return 1;
        }
    }

    printf("WaitConnectResult:timeout!\r\n");
    return 0;
}
