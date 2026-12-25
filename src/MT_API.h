#ifndef _MT_API_H_
#define _MT_API_H_

#include <string>
#include <system_error>

enum class MTSettingsMigrationResult
{
	Success,
	StartClean,
	Failed
};

struct MTSettingsMigrationContext
{
	const char *sourcePath;
	const char *destinationPath;
	const char *sourceIdentity;
	const char *targetIdentity;
	bool sourceIsLegacy;
};

using MTSettingsExcludePredicate = bool (*)(
	const char *relativePath, bool isDirectory, void *userData);

struct MTSettingsCopyError
{
	std::string relativePath;
	std::error_code error;
};

const char *MT_GetMainWindowTitle();
const char *MT_GetSettingsFolderName();
const char *MT_GetSettingsReleaseIdentity();
MTSettingsMigrationResult MT_MigrateSettings(const MTSettingsMigrationContext *context);
bool MT_CopySettingsTree(const MTSettingsMigrationContext *context,
	MTSettingsExcludePredicate exclude, void *excludeUserData,
	MTSettingsCopyError *error);
void MT_GetDefaultWindowPositionAndSize(int *defaultWindowPosX, int *defaultWindowPosY, int *defaultWindowWidth, int *defaultWindowHeight, bool *maximized);

// command line starts with
void MT_PreInit();

// then we init drivers and
void MT_GuiPreInit();

// finally when engine init is completed
void MT_PostInit();

// and in the loop
void MT_Render();
void MT_PostRenderEndFrame();

void MT_Shutdown();

// TODO:
//int MT_GetDefaultFPS();

#endif
