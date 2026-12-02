/* asgend_connector.h — C ABI for in-process Connectors (transport "library").
 *
 * Stable, versioned interface: ASGEND_CONNECTOR_ABI_VERSION changes only on
 * incompatible changes. Every exchange is a JSON-RPC 2.0 message as UTF-8
 * text, exactly as over the process and external transports, so a Connector
 * can move between transports without changing its logic.
 *
 * The library exports one function, asgend_connector_init(). The host calls
 * it once; the Connector keeps `host`, fills `out`, and normally calls
 * connector.hello and its registrations through host->call before returning.
 *
 * Threads: host->call may be used from any thread. The host calls
 * out->handle from its own threads, one call at a time per Connector.
 * Strings returned by host->call are freed with host->free_string; strings
 * returned by out->handle are freed by the host with out->free_string.
 *
 * Library Connectors run inside the daemon: a crash takes the daemon down.
 * Prefer the process transport unless latency matters.
 */
#ifndef ASGEND_CONNECTOR_ABI_H
#define ASGEND_CONNECTOR_ABI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ASGEND_CONNECTOR_ABI_VERSION 1u

typedef struct AsgendHost {
    uint32_t abi_version;          /* ASGEND_CONNECTOR_ABI_VERSION of the host */
    void *host_ctx;
    /* Send a request (with "id") or notification; returns the response as
       JSON text, or NULL for a notification. */
    char *(*call)(void *host_ctx, const char *message_json);
    void (*free_string)(void *host_ctx, char *text);
} AsgendHost;

typedef struct AsgendConnector {
    uint32_t abi_version;          /* set to ASGEND_CONNECTOR_ABI_VERSION */
    void *ctx;
    /* A request from the host (hook.invoke, file.open, ...). Return the JSON-RPC
       response text, or NULL for notifications. */
    char *(*handle)(void *ctx, const char *message_json);
    void (*free_string)(void *ctx, char *text);
    /* Called once before the library is unloaded. May be NULL. */
    void (*stop)(void *ctx);
} AsgendConnector;

/* Exported by the library. Return 0 on success. */
int asgend_connector_init(const AsgendHost *host, AsgendConnector *out);
typedef int (*asgend_connector_init_fn)(const AsgendHost *host, AsgendConnector *out);

#ifdef __cplusplus
}
#endif

#endif
