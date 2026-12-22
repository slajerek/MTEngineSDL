# Versioned settings

Applications opt in by returning a release identity from
`MT_GetSettingsReleaseIdentity()`. An empty or null identity preserves the
legacy unversioned directory. Identities have the form
`vMAJOR.MINOR.PATCH-stable` or `vMAJOR.MINOR.PATCH-unstable`.

The engine resolves settings during `SYS_InitFileSystem()`, before crash
reporting and default configuration initialization. `MT_SETTINGS_DIR` remains
an exact, hermetic override and bypasses identity resolution and migration.

On first use, the engine selects the highest complete compatible predecessor.
Stable profiles import only stable predecessors; unstable profiles may import
either channel and prefer unstable at an equal version. Newer versions are
never imported. If no versioned predecessor exists, non-empty unversioned
legacy settings are offered as a read-only source.

Migration runs in a unique sibling staging directory. The application callback
may use `MT_CopySettingsTree()` and return `Success`, `StartClean`, or `Failed`.
The engine validates the staged tree, writes and flushes
`.mt-settings-complete`, and atomically publishes it. Failed and incomplete
migrations are quarantined; the process uses an isolated fallback rather than
the source or application root.

`MT_CopySettingsTree()` does not follow links, skips special files, applies
engine exclusions to legacy roots, and reports structured path/error details.
Application callbacks own application-specific exclusions and format changes.

The completion marker records format, target, source kind and identity, and a
UTC creation timestamp. Only directories with a valid matching marker are
migration candidates.
