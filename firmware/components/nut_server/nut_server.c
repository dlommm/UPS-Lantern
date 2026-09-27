// Read-only subset of the NUT (Network UPS Tools) upsd protocol.
// Enough for upsmon and NAS/hypervisor NUT clients: LIST UPS, LIST VAR,
// GET VAR, LOGIN/LOGOUT, PRIMARY/MASTER + FSD, NUMLOGINS, optional configured
// USERNAME/PASSWORD authentication.

#include "nut_server.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_app_desc.h"
#include "lwip/sockets.h"

#include "app_cfg.h"
#include "ups_core.h"

static const char *TAG = "nut_server";

#define NUT_PORT 3493
#define UPS_NAME "ups"
#define MAX_CLIENTS 6 // NAS + hypervisors + Home Assistant NUT integration
#define NUT_LINE_MAX 128

typedef struct {
    char name[32];
    char value[64];
} nut_var_t;

// Keep the command working set off the FreeRTOS task stack.  app_cfg_t plus a
// complete NUT variable list and UPS state can exceed the 8 KB client stack
// when nested through handle_command() -> build_vars().
typedef struct {
    app_cfg_t cfg;
    ups_field_state_t states[UPS_F_MAX];
    ups_info_t info;
    nut_var_t vars[32];
    char response[192];
} nut_workspace_t;

// Forced shutdown, set by a primary upsmon ("FSD ups") so secondaries shut
// down first. Real upsd keeps it until restart; this device outlives the
// outage, so it clears once mains has been back for FSD_CLEAR_US.
#define FSD_CLEAR_US (60LL * 1000000)
static volatile bool s_fsd;
static volatile int64_t s_fsd_set_us;
static volatile int s_logins;

// Online state: AC-present when the UPS reports it, else not-discharging.
// Returns false when neither is known.
static bool line_state(const ups_field_state_t *st, bool *online, int64_t *read_us)
{
    if (st[UPS_F_AC_PRESENT].seen) {
        *online = st[UPS_F_AC_PRESENT].value != 0;
        *read_us = st[UPS_F_AC_PRESENT].read_us;
        return true;
    }
    if (st[UPS_F_DISCHARGING].seen) {
        *online = st[UPS_F_DISCHARGING].value == 0;
        *read_us = st[UPS_F_DISCHARGING].read_us;
        return true;
    }
    return false;
}

// Build the NUT variable set from current state. Returns count.
static int build_vars(nut_workspace_t *work)
{
    nut_var_t *vars = work->vars;
    const int cap = sizeof(work->vars) / sizeof(work->vars[0]);
    ups_field_state_t *st = work->states;
    ups_info_t *info = &work->info;
    ups_core_get_state(st);
    ups_core_get_info(info);

    int n = 0;
#define ADD(nm, fmt, ...) do { \
    if (n < cap) { \
        strlcpy(vars[n].name, nm, sizeof(vars[n].name)); \
        snprintf(vars[n].value, sizeof(vars[n].value), fmt, ##__VA_ARGS__); \
        n++; \
    } } while (0)

    // ups.status is the variable shutdown decisions hang on.
    char status[40] = "";
    bool ol = false;
    int64_t read_us = 0;
    line_state(st, &ol, &read_us);
    if (s_fsd && ol) {
        int64_t since = st[UPS_F_AC_PRESENT].seen ? st[UPS_F_AC_PRESENT].ts_us : read_us;
        if (since < s_fsd_set_us) since = s_fsd_set_us;
        if (esp_timer_get_time() - since > FSD_CLEAR_US) s_fsd = false;
    }
    if (s_fsd) strlcat(status, "FSD ", sizeof(status));
    strlcat(status, ol ? "OL" : "OB", sizeof(status));
    if (st[UPS_F_LOW_BATTERY].seen && st[UPS_F_LOW_BATTERY].value != 0)
        strlcat(status, " LB", sizeof(status));
    if (st[UPS_F_CHARGING].seen && st[UPS_F_CHARGING].value != 0)
        strlcat(status, " CHRG", sizeof(status));
    if (st[UPS_F_DISCHARGING].seen && st[UPS_F_DISCHARGING].value != 0)
        strlcat(status, " DISCHRG", sizeof(status));
    if (st[UPS_F_OVERLOAD].seen && st[UPS_F_OVERLOAD].value != 0)
        strlcat(status, " OVER", sizeof(status));
    if (st[UPS_F_NEED_REPLACEMENT].seen && st[UPS_F_NEED_REPLACEMENT].value != 0)
        strlcat(status, " RB", sizeof(status));
    ADD("ups.status", "%s", status);

    ADD("ups.mfr", "%s", info->attached ? (info->manufacturer[0] ? info->manufacturer
                                                                 : info->vendor) : "Unknown");
    ADD("ups.model", "%s", info->attached ? info->product : "Not attached");
    if (info->serial[0]) ADD("ups.serial", "%s", info->serial);
    ADD("device.type", "ups");
    ADD("driver.name", "esp32-ups-mon");
    ADD("driver.version", "%s", esp_app_get_description()->version);

    if (st[UPS_F_BATTERY_PCT].seen)
        ADD("battery.charge", "%.0f", st[UPS_F_BATTERY_PCT].value);
    ADD("battery.charge.low", "20");
    if (st[UPS_F_RUNTIME_S].seen)
        ADD("battery.runtime", "%.0f", st[UPS_F_RUNTIME_S].value);
    if (st[UPS_F_BATTERY_VOLTAGE].seen)
        ADD("battery.voltage", "%.1f", st[UPS_F_BATTERY_VOLTAGE].value);
    if (st[UPS_F_INPUT_VOLTAGE].seen)
        ADD("input.voltage", "%.1f", st[UPS_F_INPUT_VOLTAGE].value);
    if (st[UPS_F_INPUT_FREQ].seen)
        ADD("input.frequency", "%.1f", st[UPS_F_INPUT_FREQ].value);
    if (st[UPS_F_OUTPUT_VOLTAGE].seen)
        ADD("output.voltage", "%.1f", st[UPS_F_OUTPUT_VOLTAGE].value);
    if (st[UPS_F_OUTPUT_FREQ].seen)
        ADD("output.frequency", "%.1f", st[UPS_F_OUTPUT_FREQ].value);
    if (st[UPS_F_LOAD_PCT].seen)
        ADD("ups.load", "%.0f", st[UPS_F_LOAD_PCT].value);
    if (st[UPS_F_OUTPUT_WATTS].seen)
        ADD("ups.realpower", "%.0f", st[UPS_F_OUTPUT_WATTS].value);
    if (st[UPS_F_NOMINAL_POWER_W].seen)
        ADD("ups.realpower.nominal", "%.0f", st[UPS_F_NOMINAL_POWER_W].value);
    if (st[UPS_F_TEMPERATURE_C].seen)
        ADD("ups.temperature", "%.1f", st[UPS_F_TEMPERATURE_C].value);
#undef ADD
    return n;
}

static void send_line(int sock, const char *line)
{
    size_t pos=0,len=strlen(line);
    while(pos<len){int n=send(sock,line+pos,len-pos,0);if(n<=0)return;pos+=n;}
    send(sock, "\n", 1, 0);
}

typedef struct { bool logged_in; bool primary; char user[33]; char pass[65]; } nut_session_t;
static volatile unsigned s_clients;

static void handle_command(int sock, char *line, nut_session_t *session,
                           nut_workspace_t *work)
{
    char *buf = work->response;
    app_cfg_t *auth = &work->cfg;
    app_cfg_get(auth);
    if (strncasecmp(line,"USERNAME ",9)==0) {
        strlcpy(session->user,line+9,sizeof(session->user)); send_line(sock,"OK"); return;
    }
    if (strncasecmp(line,"PASSWORD ",9)==0) {
        strlcpy(session->pass,line+9,sizeof(session->pass)); send_line(sock,"OK"); return;
    }
    bool authorized = !auth->nut_pass[0] || (strcmp(auth->nut_user,session->user)==0 && strcmp(auth->nut_pass,session->pass)==0);
    if (!authorized && strcasecmp(line,"VER")!=0 && strcasecmp(line,"LIST UPS")!=0) {
        send_line(sock,"ERR ACCESS-DENIED"); return;
    }
    bool vars_request = strcasecmp(line,"LIST VAR " UPS_NAME)==0 || strncasecmp(line,"GET VAR " UPS_NAME " ",sizeof("GET VAR " UPS_NAME " ")-1)==0;
    if (vars_request) {
        ups_core_get_info(&work->info);
        ups_core_get_state(work->states);
        if (!work->info.attached) { send_line(sock,"ERR DRIVER-NOT-CONNECTED"); return; }
        bool ol; int64_t line_read_us;
        if (ups_core_stale() || !line_state(work->states, &ol, &line_read_us) || esp_timer_get_time()-line_read_us>30000000) { send_line(sock,"ERR DATA-STALE"); return; }
    }

    if (strcasecmp(line, "LIST UPS") == 0) {
        send_line(sock, "BEGIN LIST UPS");
        snprintf(buf, sizeof(work->response), "UPS %s \"%s\"", UPS_NAME, auth->device_name);
        send_line(sock, buf);
        send_line(sock, "END LIST UPS");
        return;
    }
    if (strcasecmp(line, "LIST VAR " UPS_NAME) == 0) {
        int n = build_vars(work);
        send_line(sock, "BEGIN LIST VAR " UPS_NAME);
        for (int i = 0; i < n; i++) {
            snprintf(buf, sizeof(work->response), "VAR " UPS_NAME " %s \"%s\"",
                     work->vars[i].name, work->vars[i].value);
            send_line(sock, buf);
        }
        send_line(sock, "END LIST VAR " UPS_NAME);
        return;
    }
    if (strncasecmp(line, "GET VAR " UPS_NAME " ", sizeof("GET VAR " UPS_NAME " ") - 1) == 0) {
        const char *want = strrchr(line, ' ') + 1;
        int n = build_vars(work);
        for (int i = 0; i < n; i++) {
            if (strcmp(work->vars[i].name, want) == 0) {
                snprintf(buf, sizeof(work->response), "VAR " UPS_NAME " %s \"%s\"",
                         work->vars[i].name, work->vars[i].value);
                send_line(sock, buf);
                return;
            }
        }
        send_line(sock, "ERR VAR-NOT-SUPPORTED");
        return;
    }
    if (strncasecmp(line, "GET UPSDESC ", 12) == 0) {
        snprintf(buf, sizeof(work->response), "UPSDESC " UPS_NAME " \"%s\"", auth->device_name);
        send_line(sock, buf);
        return;
    }
    if (strncasecmp(line, "GET NUMLOGINS ", 14) == 0) {
        // Primaries wait for this to drop before powering off.
        snprintf(buf, sizeof(work->response), "NUMLOGINS " UPS_NAME " %d", s_logins);
        send_line(sock, buf);
        return;
    }
    if (strcasecmp(line, "PRIMARY " UPS_NAME) == 0 || strcasecmp(line, "MASTER " UPS_NAME) == 0) {
        session->primary = true;
        send_line(sock, strncasecmp(line, "MASTER", 6) == 0 ? "OK MASTER-GRANTED" : "OK PRIMARY-GRANTED");
        return;
    }
    if (strcasecmp(line, "FSD " UPS_NAME) == 0) {
        if (!session->primary) { send_line(sock, "ERR ACCESS-DENIED"); return; }
        s_fsd_set_us = esp_timer_get_time();
        s_fsd = true;
        ESP_LOGW(TAG, "forced shutdown (FSD) set by primary client");
        send_line(sock, "OK FSD-SET");
        return;
    }
    // No writable variables or instant commands are exposed over NUT.
    static const char *const empty_lists[] = {"RW", "CMD", NULL};
    for (int i = 0; empty_lists[i]; i++) {
        char want[24];
        snprintf(want, sizeof(want), "LIST %s " UPS_NAME, empty_lists[i]);
        if (strcasecmp(line, want) == 0) {
            snprintf(buf, sizeof(work->response), "BEGIN %s", want);
            send_line(sock, buf);
            snprintf(buf, sizeof(work->response), "END %s", want);
            send_line(sock, buf);
            return;
        }
    }
    if (strncasecmp(line, "USERNAME ", 9) == 0 ||
        strncasecmp(line, "PASSWORD ", 9) == 0) {
        send_line(sock, "OK");
        return;
    }
    if (strcasecmp(line, "LOGIN " UPS_NAME) == 0) {
        if (!session->logged_in) __atomic_add_fetch(&s_logins, 1, __ATOMIC_SEQ_CST);
        session->logged_in = true;
        send_line(sock, "OK");
        return;
    }
    if (strcasecmp(line, "LOGOUT") == 0) {
        send_line(sock, "OK Goodbye");
        return;
    }
    if (strcasecmp(line, "VER") == 0) {
        snprintf(buf, sizeof(work->response), "esp32-ups-mon %s (NUT compatible)",
                 esp_app_get_description()->version);
        send_line(sock, buf);
        return;
    }
    if (strcasecmp(line, "STARTTLS") == 0) {
        send_line(sock, "ERR FEATURE-NOT-SUPPORTED");
        return;
    }
    send_line(sock, "ERR UNKNOWN-COMMAND");
}

static void client_task(void *arg)
{
    int sock = (int)(intptr_t)arg;
    char line[NUT_LINE_MAX];
    size_t pos = 0;
    nut_session_t session = {0};
    bool overflow = false;
    nut_workspace_t *work = calloc(1, sizeof(*work));
    if (!work) {
        close(sock);
        __atomic_sub_fetch(&s_clients, 1, __ATOMIC_SEQ_CST);
        vTaskDelete(NULL);
        return;
    }

    struct timeval tv = {.tv_sec = 120};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct timeval send_tv={.tv_sec=5};
    setsockopt(sock,SOL_SOCKET,SO_SNDTIMEO,&send_tv,sizeof(send_tv));

    while (true) {
        char c;
        int r = recv(sock, &c, 1, 0);
        if (r <= 0) break;
        if (c == '\n') {
            line[pos] = '\0';
            // Strip trailing CR
            if (pos > 0 && line[pos - 1] == '\r') line[pos - 1] = '\0';
            if (overflow) send_line(sock,"ERR INVALID-ARGUMENT");
            else if (line[0]) {
                bool logout = strcasecmp(line, "LOGOUT") == 0;
                handle_command(sock, line, &session, work);
                if (logout) break;
            }
            overflow = false;
            pos = 0;
        } else if (pos < NUT_LINE_MAX - 1) {
            if (c == 0) overflow = true;
            else line[pos++] = c;
        } else { overflow = true; }
    }
    if (session.logged_in) __atomic_sub_fetch(&s_logins, 1, __ATOMIC_SEQ_CST);
    free(work);
    close(sock);
    __atomic_sub_fetch(&s_clients, 1, __ATOMIC_SEQ_CST);
    vTaskDelete(NULL);
}

static void server_task(void *arg)
{
    int listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener < 0) {
        ESP_LOGE(TAG, "socket failed");
        vTaskDelete(NULL);
        return;
    }
    int opt = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(NUT_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(listener, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(listener, 2) < 0) {
        ESP_LOGE(TAG, "bind/listen failed");
        close(listener);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "NUT server listening on :%d (ups name '%s')", NUT_PORT, UPS_NAME);

    while (true) {
        int sock = accept(listener, NULL, NULL);
        if (sock < 0) continue;

        app_cfg_t cfg;
        app_cfg_get(&cfg);
        if (!cfg.nut_enabled || __atomic_load_n(&s_clients, __ATOMIC_SEQ_CST) >= MAX_CLIENTS) {
            close(sock);
            continue;
        }
        // The bulky per-client workspace is heap allocated; retain 8 KB here
        // for lwIP call depth and protocol headroom.
        __atomic_add_fetch(&s_clients, 1, __ATOMIC_SEQ_CST);
        if (xTaskCreate(client_task, "nut_client", 8192, (void *)(intptr_t)sock,
                        5, NULL) != pdPASS) {
            __atomic_sub_fetch(&s_clients, 1, __ATOMIC_SEQ_CST);
            close(sock);
        }
    }
}

esp_err_t nut_server_start(void)
{
    if (xTaskCreate(server_task, "nut_server", 4096, NULL, 5, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
