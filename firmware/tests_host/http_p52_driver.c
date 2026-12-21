/* Driver for tests_host/test_http_p52.py: upstream vm_api.c over port/hl_http_client.c + fake_http_plat.c. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vm_api.h"
#include "esp_tls.h"
#include "task.h" /* SYNC 093f5309: BaseType_t for the fakes below */

/* SYNC 14aa2e13: vm_api.c now asks the network_proxy layer for a transport; port/hl_sync_shims.c (the real port
 * file) is linked in and needs these two platform symbols. No proxy is ever configured in this test, and vm_api.c
 * does not open TLS through network_proxy_tls_connect(), so reaching the TLS fake is a test failure. */
void taskENTER_CRITICAL(void) {}
void taskEXIT_CRITICAL(void) {}
/* SYNC 093f5309: vm_api.c's request budget names the calling task; port/hl_sync_shims.c asks whether it is in an
 * interrupt. One task here. */
void *xTaskGetCurrentTaskHandle(void) { return (void *)1; }
BaseType_t xPortIsInsideInterrupt(void) { return pdFALSE; }
int esp_tls_conn_new_sync(const char *hostname, int hostlen, int port, const esp_tls_cfg_t *cfg, esp_tls_t *tls) {
    (void)hostname; (void)hostlen; (void)port; (void)cfg; (void)tls;
    fprintf(stderr, "unexpected esp_tls_conn_new_sync in vm_api host test\n");
    abort();
}

extern int fake_tls_ready, fake_connects;

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    const char *cmd = argv[1];
    if (!strcmp(cmd, "mint")) {
        vm_api_set_sdk_token(argc > 4 ? argv[4] : NULL);
        vm_device_tokens_t t = {0};
        int rc = vm_api_mint_device_token(argv[2], argv[3], &t);
        if (rc) printf("ERR %d\n", rc); else printf("OK %s %s\n", t.access_token, t.refresh_token);
        vm_device_tokens_free(&t);
    } else if (!strcmp(cmd, "refresh")) {
        vm_api_set_sdk_token(argc > 5 ? argv[5] : NULL);
        vm_device_tokens_t t = {0};
        vm_token_refresh_method_t m = VM_TOKEN_REFRESH_NONE;
        int rc = vm_api_refresh_device_token(strcmp(argv[2], "-") ? argv[2] : NULL, argv[3], argv[4], &t, &m);
        if (rc) printf("ERR %d\n", rc); else printf("OK %s %s method=%d\n", t.access_token, t.refresh_token, (int)m);
        vm_device_tokens_free(&t);
    } else if (!strcmp(cmd, "vms") || !strcmp(cmd, "vms-notls")) {
        if (!strcmp(cmd, "vms-notls")) fake_tls_ready = 0;
        vm_info_t v[VM_API_MAX_VMS] = {0};
        int n = vm_api_fetch_vms(argv[2], v, VM_API_MAX_VMS);
        if (n < 0) {
            if (!fake_tls_ready) printf("ERR %d connects=%d\n", n, fake_connects);
            else printf("ERR %d\n", n);
        } else {
            const vm_info_t *d = vm_find_default(v, n);
            printf("OK %d %s %s default=%d\n", n, d ? d->vm_name : "-", d && d->vm_id ? d->vm_id : "-",
                   d ? d->is_default : 0);
        }
        vm_list_free(v, n > 0 ? n : 0);
    } else if (!strcmp(cmd, "wake") && argc > 3) {
        /* SYNC 093f5309 (d2d33aff/78178573): POST /vm/wake. "answered" = vm_api_last_answer_us() moved (any HTTPS
         * status; setup uses it to tell "Muse not reachable over this network" from a refusal). */
        long after = -7;
        int64_t before = vm_api_last_answer_us();
        int rc = vm_api_wake_vm(argv[2], argv[3], &after);
        printf("%s %d after=%ld answered=%d\n", rc ? "ERR" : "OK", rc, after, vm_api_last_answer_us() != before);
    }
    return 0;
}
