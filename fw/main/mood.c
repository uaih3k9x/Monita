#include "mood.h"
#include "touch.h"               // g_touched（久闲计时被摸即清零）
#include "freertos/task.h"       // xTaskGetTickCount / pdMS_TO_TICKS
#include "esp_log.h"
#include <string.h>
#include <stdio.h>

static const char *TAG = "mood";

// 六态 + 蔫/热（移植自 index.html MOODS，眼形为主）
const mood_t MOODS[] = {
    //          shape        hw  hh  glow   glow_r glow_g glow_b  brth  blink  shake  blush  sweat  tear   bubble
    {"happy",     EYE_ROUND,   38, 52, 26,  0.78f, 0.92f, 1.00f,  1.0f, true,  false, true,  false, false, ""},
    {"grin",      EYE_HAPPY,   46, 34, 24,  0.55f, 1.00f, 0.86f,  1.0f, false, false, true,  false, false, ""},
    {"busy",      EYE_STRAIN,  38, 28, 16,  1.00f, 0.76f, 0.30f,  1.9f, true,  false, false, true,  false, "clash 满载…"},
    {"surprised", EYE_WIDE,    48, 60, 34,  0.65f, 0.95f, 1.00f,  1.0f, true,  false, true,  false, false, "咦？新设备"},
    {"offline",   EYE_SQUEEZE, 40, 44, 14,  0.48f, 0.65f, 0.95f,  1.0f, false, true,  false, false, true,  "WAN 掉了…"},
    {"sleepy",    EYE_SLEEPY,  42, 30, 12,  0.58f, 0.64f, 0.92f,  0.5f, false, false, false, false, false, "z z z"},
    {"wilt",      EYE_STRAIN,  38, 26, 14,  0.55f, 0.62f, 0.70f,  0.7f, true,  false, false, false, false, ""},
    {"hot",       EYE_STRAIN,  40, 24, 18,  1.00f, 0.42f, 0.25f,  2.1f, true,  false, true,  true,  false, ""},
};

stat_t              g_stat = {0};
int16_t             g_sig_hist[SIG_HIST_N] = {0};
int                 g_sig_head = 0, g_sig_cnt = 0;
int32_t             g_dl_hist[THR_HIST_N] = {0};
int32_t             g_ul_hist[THR_HIST_N] = {0};
int                 g_thr_head = 0, g_thr_cnt = 0;
volatile int        g_mood = M_HAPPY;
char                g_dyn_bub[64] = "";
char                g_evt_bub[64] = "";
volatile int        g_evt_mood  = M_SURPRISED;
volatile TickType_t g_evt_until = 0;

static long jnum(cJSON *o, const char *k, long def)
{
    cJSON *i = cJSON_GetObjectItem(o, k);
    return (i && cJSON_IsNumber(i)) ? (long)i->valuedouble : def;
}

static void jstr(cJSON *o, const char *k, char *dst, size_t sz)
{
    cJSON *i = cJSON_GetObjectItem(o, k);
    const char *s = (i && cJSON_IsString(i)) ? i->valuestring : "";
    strncpy(dst, s, sz - 1);
    dst[sz - 1] = 0;
}

const char *mood_isp_name(void)
{
    const char *p = g_stat.isp;
    if (!p[0]) return "-";
    if (!strcmp(p, "46000") || !strcmp(p, "46002") || !strcmp(p, "46004") ||
        !strcmp(p, "46007") || !strcmp(p, "46008")) return "CMCC";
    if (!strcmp(p, "46001") || !strcmp(p, "46006") || !strcmp(p, "46009")) return "CUCC";
    if (!strcmp(p, "46003") || !strcmp(p, "46005") || !strcmp(p, "46011")) return "CTCC";
    if (!strcmp(p, "46015")) return "CBN";
    return p;
}

// face.json → mood：情绪两轴
//   吞吐轴 = 忙不忙（迟滞：进 >250k / 退 <120k）
//   信号轴 = 舒不舒服（grin / happy / 蔫），三档各留死区迟滞；模组瞬时无效读数沿用上一拍
static TickType_t s_motion_t = 0;    // 最近一次 IMU 运动时间戳
void mood_note_motion(void) { s_motion_t = xTaskGetTickCount(); }

static bool s_busy = false;          // 吞吐忙碌迟滞态
static int  s_sig  = M_HAPPY;        // 信号档迟滞态（grin/happy/wilt）
static long s_rsrp = -90, s_sinr = 10;  // 上一拍有效信号（滤无效用）
static int  s_heat = 0;              // 0=正常 1=偏热 2=热 3=过热（带迟滞）

#define HEAT_WARM_ON   45
#define HEAT_HOT_ON    55
#define HEAT_CRIT_ON   75
#define HEAT_WARM_OFF  42
#define HEAT_HOT_OFF   52
#define HEAT_CRIT_OFF  70

static int update_heat_level(int online, int temp)
{
    if (!online || temp <= 0 || temp > 120) { s_heat = 0; return s_heat; }

    switch (s_heat) {
        case 3:
            if (temp < HEAT_CRIT_OFF) s_heat = 2;
            break;
        case 2:
            if (temp >= HEAT_CRIT_ON) s_heat = 3;
            else if (temp < HEAT_HOT_OFF) s_heat = 1;
            break;
        case 1:
            if (temp >= HEAT_HOT_ON) s_heat = 2;
            else if (temp < HEAT_WARM_OFF) s_heat = 0;
            break;
        default:
            if (temp >= HEAT_CRIT_ON) s_heat = 3;
            else if (temp >= HEAT_HOT_ON) s_heat = 2;
            else if (temp >= HEAT_WARM_ON) s_heat = 1;
            else s_heat = 0;
            break;
    }
    return s_heat;
}

static int map_mood(cJSON *j)
{
    if (jnum(j, "online", 1) == 0) return M_OFFLINE;          // 断网（最高优先）
    long dl = jnum(j, "dl_bps", 0), ul = jnum(j, "ul_bps", 0);
    long thr = dl + ul;

    // 滤无效：rsrp 必须落在合理范围(-150..-30)，否则沿用上一拍（模组会瞬时报 0/异常）
    long rr = jnum(j, "rsrp", 0), ss = jnum(j, "sinr", 99);
    if (rr <= -30 && rr >= -150) { s_rsrp = rr; s_sinr = ss; }
    long rsrp = s_rsrp, sinr = s_sinr;

    // 推进 RSRP 历史（趋势图用）
    g_sig_hist[g_sig_head] = (int16_t)rsrp;
    g_sig_head = (g_sig_head + 1) % SIG_HIST_N;
    if (g_sig_cnt < SIG_HIST_N) g_sig_cnt++;

    // 吞吐轴：忙碌迟滞（5G CPE 正常档：>2.5MB/s 进忙碌，<1.0MB/s 退出）
    if (s_busy) { if (thr < 1000000) s_busy = false; }
    else        { if (thr > 2500000) s_busy = true;  }
    if (s_busy) return M_BUSY;

    // 信号轴：三档迟滞，边界各留死区，临界不闪
    switch (s_sig) {
        case M_GRIN: if (rsrp < -95 && sinr < 10) s_sig = M_HAPPY; break;   // 跌出美滋滋
        case M_WILT: if (rsrp > -100 || sinr > 8) s_sig = M_HAPPY; break;   // 缓过来
        default:     if (rsrp >= -90 || sinr >= 12)      s_sig = M_GRIN;    // 升到美滋滋
                     else if (rsrp < -107 && sinr < 5)   s_sig = M_WILT;    // 跌到蔫
                     break;
    }
    return s_sig;
}

void mood_update(cJSON *j)
{
    long dl = jnum(j, "dl_bps", 0), ul = jnum(j, "ul_bps", 0);
    long thr = dl + ul;
    int  online = (int)jnum(j, "online", 1);
    int  bandc  = (int)jnum(j, "band_count", 0);
    cJSON *jm = cJSON_GetObjectItem(j, "mode");
    const char *mode = (jm && cJSON_IsString(jm)) ? jm->valuestring : "";

    // 存一份原始数值供数值页/全息卡显示
    g_stat.online = online; g_stat.band_count = bandc;
    g_stat.rsrp = (int)jnum(j, "rsrp", 0);  g_stat.sinr = (int)jnum(j, "sinr", 0);
    g_stat.temp = (int)jnum(j, "temp", 0);  g_stat.dl = dl;  g_stat.ul = ul;
    g_dl_hist[g_thr_head] = (int32_t)(dl / 1000);
    g_ul_hist[g_thr_head] = (int32_t)(ul / 1000);
    g_thr_head = (g_thr_head + 1) % THR_HIST_N;
    if (g_thr_cnt < THR_HIST_N) g_thr_cnt++;
    strncpy(g_stat.mode, mode, sizeof g_stat.mode - 1); g_stat.mode[sizeof g_stat.mode - 1] = 0;
    jstr(j, "band",  g_stat.band,  sizeof g_stat.band);
    jstr(j, "band1", g_stat.band1, sizeof g_stat.band1);
    jstr(j, "isp",   g_stat.isp,   sizeof g_stat.isp);
    jstr(j, "pci",   g_stat.pci,   sizeof g_stat.pci);

    int target = map_mood(j);
    int heat = update_heat_level(online, g_stat.temp);
    if (heat > 0 && target != M_OFFLINE) target = M_HOT;  // 过热优先于忙/困/信号差，离线仍最高优先

    // E4 久闲→sleepy：信号好(grin/happy) + 吞吐持续很低 ~5min
    static int idle_polls = 0;
    if (g_touched || (xTaskGetTickCount() - s_motion_t) < pdMS_TO_TICKS(8000)) idle_polls = 0;
    else if ((target == M_HAPPY || target == M_GRIN) && thr < 150000) {   // 没流量门槛 150k/s（后台/轻量也算闲）
        if (idle_polls < 9999) idle_polls++;
    } else idle_polls = 0;
    if (idle_polls >= 300) target = M_SLEEPY;   // 300×1s ≈ 5min 打盹（poll 改 1s 后同步）

    // 防抖：新 mood 连续 2 次轮询稳定才切换（offline 立即生效）
    static int cand = M_HAPPY, cand_cnt = 0;
    if (target == M_OFFLINE || target == g_mood) {
        g_mood = target; cand_cnt = 0;
    } else if (target == cand) {
        if (++cand_cnt >= 2) { g_mood = target; cand_cnt = 0; }
    } else { cand = target; cand_cnt = 1; }

    // E2 事件检测（与上一拍比）→ 临时盖 surprised + 短气泡 4.5s
    static int  prev_init = 0, prev_online = 1, prev_bandc = -1;
    static char prev_mode[24] = "", prev_pci[12] = "";
    if (prev_init) {
        int fired = 0;
        if (online && !prev_online) {
            strcpy(g_evt_bub, "上线啦~"); fired = 1;
        } else if (bandc != prev_bandc && bandc > 0 && prev_bandc > 0) {
            snprintf(g_evt_bub, sizeof g_evt_bub, "载波%s%dCC",
                     bandc > prev_bandc ? "↑→" : "↓→", bandc);
            fired = 1;
        } else if (mode[0] && prev_mode[0] && strcmp(mode, prev_mode) != 0) {
            snprintf(g_evt_bub, sizeof g_evt_bub, "切 %s", mode);
            fired = 1;
        } else if (online && g_stat.pci[0] && prev_pci[0] && strcmp(g_stat.pci, prev_pci) != 0) {
            snprintf(g_evt_bub, sizeof g_evt_bub, "切 PCI %s", g_stat.pci);
            fired = 1;
        }
        if (fired) {
            g_evt_mood  = M_SURPRISED;
            g_evt_until = xTaskGetTickCount() + pdMS_TO_TICKS(4500);
            ESP_LOGI(TAG, "事件→%s", g_evt_bub);
        }
    }
    prev_online = online; prev_bandc = bandc;
    strncpy(prev_mode, mode, sizeof prev_mode - 1);
    prev_mode[sizeof prev_mode - 1] = 0;
    if (g_stat.pci[0]) {
        strncpy(prev_pci, g_stat.pci, sizeof prev_pci - 1);
        prev_pci[sizeof prev_pci - 1] = 0;
    }
    prev_init = 1;

    // E3 稳态动态气泡：busy 显实时吞吐，offline/sleepy 走性格台词，其余空
    if (g_mood == M_BUSY) {
        double mbps = (dl >= ul ? dl : ul) / 1e6;
        snprintf(g_dyn_bub, sizeof g_dyn_bub, "%s%.1fM/s",
                 dl >= ul ? "↓" : "↑", mbps);
    } else if (g_mood == M_OFFLINE) {
        strcpy(g_dyn_bub, "WAN 掉了…");
    } else if (g_mood == M_SLEEPY) {
        strcpy(g_dyn_bub, "z z z");
    } else if (g_mood == M_HOT) {
        if (s_heat >= 3) snprintf(g_dyn_bub, sizeof g_dyn_bub, "过热 %d℃", g_stat.temp);
        else if (s_heat == 2) snprintf(g_dyn_bub, sizeof g_dyn_bub, "好热 %d℃", g_stat.temp);
        else snprintf(g_dyn_bub, sizeof g_dyn_bub, "有点烫 %d℃", g_stat.temp);
    } else {
        g_dyn_bub[0] = 0;   // grin/happy/wilt 稳态无气泡
    }
}
