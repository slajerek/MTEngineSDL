#ifndef _MT_SETTINGS_MIGRATION_H_
#define _MT_SETTINGS_MIGRATION_H_

#include <filesystem>

// Resolves a version-aware settings directory below applicationRoot. Both
// input and returned paths are absolute native paths. The returned directory
// exists and has a trailing preferred separator.
std::filesystem::path MT_ResolveSettingsDirectory(
	const std::filesystem::path &applicationRoot);

#endif
