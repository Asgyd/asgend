/* Connector runtime stubs for unit tests that link catalog code without the daemon. */
#include "connector.h"

void connectors_catalog_append(Runtime *rt, CatalogKind kind, Catalog *catalog, int preview_lines) {
    (void)rt; (void)kind; (void)catalog; (void)preview_lines;
}
