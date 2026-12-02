# Versions, compatibility, migration

- **SDK version** (`sdk_version` in the manifest, `connector.hello`): semver. The host accepts Connectors of the same major version (1.x) and answers `-32012` otherwise. Minor versions only add methods, optional fields, hooks and permissions.
- **Protocol schemas** (`connector-sdk/schemas/`) are versioned with the SDK; the host embeds them, so a Connector that passes `asgend-connector test` of a version is accepted by hosts of that version.
- **C ABI** (`ASGEND_CONNECTOR_ABI_VERSION`): changes only on an incompatible change of the library interface; the host refuses a library with another ABI version.
- **Deprecation policy**: a method or field is marked deprecated in the protocol reference for at least one minor version before it is removed in the next major version. SDK 1.0 deprecates nothing.
- **Your Connector's version** (`version`): semver; a new version keeps its approval when id, transport, permissions and integrity stay the same.

## Migration notes

- 1.0: first release.
