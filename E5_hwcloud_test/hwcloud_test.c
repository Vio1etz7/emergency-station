/*
 * E5_hwcloud_test —— 只做一件事：把温湿度光照报到华为云 IoTDA
 *
 * 目的：验证「板子能连真华为云」这条链路，不改动已跑通的 E1 主控程序。
 * 依赖：iot_link（D12 例程同款），明文 1883，security.type = NONE。
 *
 * 验收三条：
 *   1) 串口打印 oc_mqtt_profile_connect succed!
 *   2) 控制台设备 gw-ia1 显示在线
 *   3) 设备详情 → 最新数据里 Temperature / Humidity / Lux 在跳
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "cmsis_os2.h"
#include "ohos_init.h"

#include "dtls_al.h"
#include "mqtt_al.h"
#include "oc_mqtt_al.h"
#include "oc_mqtt_profile.h"

#include "E53_IA1.h"
#include "wifi_connect.h"
#include "hwcloud_secret.h"

#define TASK_STACK   8192
#define TASK_PRIO    24
#define REPORT_MS    5000
#define BOOT_DELAY   300     /* 3 秒，等 Wi-Fi 稳 */

/* E53_IA1 驱动只 extern，实体要自己定义（同 E1 的写法） */
E53_IA1_Data_TypeDef E53_IA1_Data;

static volatile int g_connected = 0;
static volatile int g_rx_count = 0;
static volatile int g_tx_count = 0;

/* ---------------------------------------------------------------- 上报 */
static void ReportOnce(void)
{
    oc_mqtt_profile_service_t service;
    oc_mqtt_profile_kv_t temp_kv, humi_kv, lux_kv;
    int t, h, l, ret;

    if (g_connected != 1) {
        return;
    }

    E53_IA1_Read_Data();
    t = (int)E53_IA1_Data.Temperature;
    h = (int)E53_IA1_Data.Humidity;
    l = (int)E53_IA1_Data.Lux;

    memset(&service, 0, sizeof(service));
    memset(&temp_kv, 0, sizeof(temp_kv));
    memset(&humi_kv, 0, sizeof(humi_kv));
    memset(&lux_kv, 0, sizeof(lux_kv));

    service.service_id = "Environment";
    service.event_time = NULL;
    service.service_property = &temp_kv;
    service.nxt = NULL;

    temp_kv.key = "Temperature";
    temp_kv.value = &t;
    temp_kv.type = EN_OC_MQTT_PROFILE_VALUE_INT;
    temp_kv.nxt = &humi_kv;

    humi_kv.key = "Humidity";
    humi_kv.value = &h;
    humi_kv.type = EN_OC_MQTT_PROFILE_VALUE_INT;
    humi_kv.nxt = &lux_kv;

    lux_kv.key = "Lux";
    lux_kv.value = &l;
    lux_kv.type = EN_OC_MQTT_PROFILE_VALUE_INT;
    lux_kv.nxt = NULL;

    ret = oc_mqtt_profile_propertyreport(NULL, &service);
    g_tx_count++;
    if ((g_tx_count % 6) == 1) {   /* 每 30 秒打一条，避免刷屏 */
        printf("[CLOUD] 上报 #%d T=%d H=%d L=%d ret=%d\r\n", g_tx_count, t, h, l, ret);
    }
}

/* ------------------------------------------------------------ 命令回调 */
/* 本回调运行在 paho 自己的任务里（栈已调为 4 KB）。
 * 这里只做两件事：把报文与 request_id 拷进静态缓冲、置标志，立即返回。
 * 绝对不能在回调里 publish——paho 的发布不可重入，在接收回调里发回执
 * 会把自己锁死（实测现象：IoTDA 报“命令超时”，板子从此不再上报）。 */
static char s_body[192];
static char s_req_id[64];
static volatile int s_cmd_pending = 0;

static int MsgRcv(oc_mqtt_profile_msgrcv_t *msg)
{
    int len;

    if ((msg->msg == NULL) || (msg->msg_len <= 0)) {
        return 0;
    }

    len = msg->msg_len;
    if (len > (int)sizeof(s_body) - 1) {
        len = (int)sizeof(s_body) - 1;
    }
    memcpy(s_body, msg->msg, len);
    s_body[len] = '\0';

    s_req_id[0] = '\0';
    if (msg->request_id != NULL) {
        strncpy(s_req_id, msg->request_id, sizeof(s_req_id) - 1);
        s_req_id[sizeof(s_req_id) - 1] = '\0';
    }

    s_cmd_pending = 1;
    return 0;
}

/* ---------------------------------------------------- 命令处理（主任务里） */
static void HandlePendingCmd(void)
{
    oc_mqtt_profile_cmdresp_t resp;
    char *k;
    char *c;
    int led = -1;

    if (s_cmd_pending == 0) {
        return;
    }
    s_cmd_pending = 0;

    k = strstr(s_body, "led");
    if (k != NULL) {
        c = strchr(k, ':');
        if ((c != NULL) && ((c[1] == '0') || (c[1] == '1'))) {
            led = (c[1] == '1') ? 1 : 0;
        }
    }

    if (led == 1) {
        Light_StatusSet(ON);          /* E53_IA1 补光灯：GPIO_14 */
    } else if (led == 0) {
        Light_StatusSet(OFF);
    }

    printf("[CLOUD] 下行 led=%d 灯=%s 报文=%.100s\r\n", led,
           (led == 1) ? "亮" : ((led == 0) ? "灭" : "未解析"), s_body);

    memset(&resp, 0, sizeof(resp));
    resp.ret_code = 0;
    resp.request_id = s_req_id;
    resp.paras = NULL;
    (void)oc_mqtt_profile_cmdresp(NULL, &resp);
    printf("[CLOUD] 已回命令响应\r\n");
}

/* -------------------------------------------------------------- 主任务 */
static void CloudTask(void *arg)
{
    oc_mqtt_profile_connect_t para;
    int ret;

    (void)arg;

    printf("\r\n===== E5 华为云上报测试 =====\r\n");
    printf("[BOOT] 服务器 %s:%s\r\n", HW_SERVER, HW_PORT);
    printf("[BOOT] 设备   %s\r\n", HW_DEVICE_ID);

    WifiConnect(HW_WIFI_SSID, HW_WIFI_PWD);
    osDelay(BOOT_DELAY);

    E53_IA1_Init();

    dtls_al_init();
    mqtt_al_init();
    oc_mqtt_init();

    memset(&para, 0, sizeof(para));
    para.boostrap = 0;
    para.device_id = HW_DEVICE_ID;
    para.device_passwd = HW_DEVICE_SECRET;
    para.server_addr = HW_SERVER;
    para.server_port = HW_PORT;
    para.life_time = 60;
    para.rcvfunc = MsgRcv;
    para.security.type = EN_DTLS_AL_SECURITY_TYPE_NONE;

    ret = oc_mqtt_profile_connect(&para);
    if (ret == (int)en_oc_mqtt_err_ok) {
        g_connected = 1;
        printf("[CLOUD] oc_mqtt_profile_connect succed!\r\n");
    } else {
        printf("[CLOUD] oc_mqtt_profile_connect faild! ret=%d\r\n", ret);
    }

    {
        uint32_t next_report = osKernelGetTickCount();

        while (1) {
            HandlePendingCmd();                 /* 200 ms 轮询，回执来得及 */

            if ((g_connected == 1) &&
                ((int)(osKernelGetTickCount() - next_report) >= 0)) {
                ReportOnce();
                next_report += (REPORT_MS / 10);
            }
            osDelay(20);                        /* 20 tick = 200 ms */
        }
    }
}

static void CloudEntry(void)
{
    osThreadAttr_t attr;
    memset(&attr, 0, sizeof(attr));
    attr.name = "CloudTask";
    attr.attr_bits = 0U;
    attr.cb_mem = NULL;
    attr.cb_size = 0U;
    attr.stack_size = TASK_STACK;
    attr.priority = TASK_PRIO;

    if (osThreadNew((osThreadFunc_t)CloudTask, NULL, &attr) == NULL) {
        printf("[BOOT] 创建 CloudTask 失败\r\n");
    }
}

APP_FEATURE_INIT(CloudEntry);
