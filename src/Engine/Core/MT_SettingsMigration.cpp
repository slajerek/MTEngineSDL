#include "MT_SettingsMigration.h"
#include "MT_API.h"
#include "DBG_Log.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <map>
#include <random>
#include <sstream>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#include <io.h>		// _get_osfhandle
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace
{
struct Identity
{
	uint64_t major = 0, minor = 0, patch = 0;
	std::string channel;
	std::string text;
};

struct Marker
{
	std::string sourceKind;
	std::string sourceIdentity;
};

static std::string Utf8(const fs::path &path)
{
#if defined(_WIN32)
	auto value = path.u8string();
	return std::string(value.begin(), value.end());
#else
	return path.string();
#endif
}

static fs::path WithTrailingSeparator(fs::path path)
{
	path /= "";
	return path;
}

static bool ParseNumber(const std::string &text, uint64_t &value)
{
	if (text.empty() || (text.size() > 1 && text[0] == '0'))
		return false;
	value = 0;
	for (char c : text)
	{
		if (c < '0' || c > '9' || value > (UINT64_MAX - (c - '0')) / 10)
			return false;
		value = value * 10 + (c - '0');
	}
	return true;
}

static bool ParseIdentity(const std::string &text, Identity &identity)
{
	if (text.size() < 12 || text[0] != 'v')
		return false;
	size_t channelAt = text.rfind('-');
	if (channelAt == std::string::npos)
		return false;
	std::string channel = text.substr(channelAt + 1);
	if (channel != "stable" && channel != "unstable")
		return false;
	std::string version = text.substr(1, channelAt - 1);
	size_t first = version.find('.');
	size_t second = first == std::string::npos ? first : version.find('.', first + 1);
	if (first == std::string::npos || second == std::string::npos ||
		version.find('.', second + 1) != std::string::npos)
		return false;
	if (!ParseNumber(version.substr(0, first), identity.major) ||
		!ParseNumber(version.substr(first + 1, second - first - 1), identity.minor) ||
		!ParseNumber(version.substr(second + 1), identity.patch))
		return false;
	identity.channel = channel;
	identity.text = text;
	return true;
}

static int CompareVersion(const Identity &a, const Identity &b)
{
	if (a.major != b.major) return a.major < b.major ? -1 : 1;
	if (a.minor != b.minor) return a.minor < b.minor ? -1 : 1;
	if (a.patch != b.patch) return a.patch < b.patch ? -1 : 1;
	return 0;
}

static bool IsEngineEntry(const std::string &name)
{
	if (name == ".mt-settings-complete" || name == "crash-reports")
		return true;
#if defined(_WIN32)
	std::string lower = name;
	std::transform(lower.begin(), lower.end(), lower.begin(),
		[](unsigned char c) { return (char)std::tolower(c); });
	if (lower == "cache")
		return true;
#else
	if (name == "Cache")
		return true;
#endif
	Identity ignored;
	if (ParseIdentity(name, ignored))
		return true;
	return name.find(".migrating-") != std::string::npos ||
		name.find(".incomplete-") != std::string::npos ||
		name.find(".failed-") != std::string::npos;
}

static bool EnsurePrivateDirectory(const fs::path &path, std::error_code &ec)
{
	fs::create_directories(path, ec);
	if (ec)
		return false;
#if !defined(_WIN32)
	if (::chmod(path.c_str(), S_IRWXU) != 0)
	{
		ec = std::error_code(errno, std::generic_category());
		return false;
	}
#endif
	return true;
}

static std::string UniqueToken()
{
	std::random_device random;
	std::ostringstream out;
#if defined(_WIN32)
	out << GetCurrentProcessId();
#else
	out << getpid();
#endif
	out << "-" << std::hex << random() << random();
	return out.str();
}

static bool ReadMarker(const fs::path &directory, const Identity &expected,
	Marker *result = nullptr)
{
	std::error_code ec;
	fs::path path = directory / ".mt-settings-complete";
	if (fs::is_symlink(fs::symlink_status(path, ec)) || ec ||
		!fs::is_regular_file(path, ec) || ec || fs::file_size(path, ec) > 4096 || ec)
		return false;
	std::ifstream input(path, std::ios::binary);
	std::string contents((std::istreambuf_iterator<char>(input)), {});
	if ((!input.good() && !input.eof()) || contents.find('\0') != std::string::npos)
		return false;
	std::map<std::string, std::string> values;
	std::istringstream lines(contents);
	std::string line;
	while (std::getline(lines, line))
	{
		size_t equal = line.find('=');
		if (equal == std::string::npos || !values.emplace(line.substr(0, equal),
			line.substr(equal + 1)).second)
			return false;
	}
	if (values["format"] != "1" || values["target"] != expected.text ||
		(values["source_kind"] != "versioned" && values["source_kind"] != "legacy" &&
		 values["source_kind"] != "none") || values["created_utc"].empty())
		return false;
	Identity source;
	if ((values["source_kind"] == "versioned") !=
		ParseIdentity(values["source_identity"], source))
		return false;
	if (result)
	{
		result->sourceKind = values["source_kind"];
		result->sourceIdentity = values["source_identity"];
	}
	return true;
}

static bool WriteMarker(const fs::path &directory, const Identity &target,
	const char *sourceKind, const char *sourceIdentity, std::error_code &ec)
{
	std::time_t now = std::time(nullptr);
	std::tm utc = {};
#if defined(_WIN32)
	gmtime_s(&utc, &now);
#else
	gmtime_r(&now, &utc);
#endif
	char timestamp[32];
	std::strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", &utc);
	fs::path path = directory / ".mt-settings-complete";
#if defined(_WIN32)
	FILE *file = _wfopen(path.c_str(), L"wb");
#else
	FILE *file = std::fopen(path.c_str(), "wb");
#endif
	if (!file)
	{
		ec = std::error_code(errno, std::generic_category());
		return false;
	}
	std::string data = "format=1\ntarget=" + target.text + "\nsource_kind=" +
		sourceKind + "\nsource_identity=" + sourceIdentity +
		"\ncreated_utc=" + timestamp + "\n";
	bool ok = std::fwrite(data.data(), 1, data.size(), file) == data.size() &&
		std::fflush(file) == 0;
#if defined(_WIN32)
	if (ok) ok = FlushFileBuffers((HANDLE)_get_osfhandle(_fileno(file))) != 0;
#else
	if (ok) ok = ::fsync(fileno(file)) == 0;
#endif
	if (std::fclose(file) != 0) ok = false;
	if (!ok) ec = std::error_code(errno, std::generic_category());
	return ok;
}

static bool ValidateTree(const fs::path &root, std::error_code &ec)
{
	fs::recursive_directory_iterator it(root,
		fs::directory_options::none, ec), end;
	for (; !ec && it != end; it.increment(ec))
	{
		fs::file_status status = it->symlink_status(ec);
		if (ec || fs::is_symlink(status) ||
			(!fs::is_directory(status) && !fs::is_regular_file(status)))
		{
			if (!ec) ec = std::make_error_code(std::errc::operation_not_permitted);
			return false;
		}
#if defined(_WIN32)
		DWORD attributes = GetFileAttributesW(it->path().c_str());
		if (attributes != INVALID_FILE_ATTRIBUTES &&
			(attributes & FILE_ATTRIBUTE_REPARSE_POINT))
		{
			ec = std::make_error_code(std::errc::operation_not_permitted);
			return false;
		}
#endif
	}
	return !ec;
}

static bool LegacyExists(const fs::path &root)
{
	std::error_code ec;
	for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
		if (!IsEngineEntry(Utf8(it->path().filename())))
			return true;
	return false;
}

static fs::path IsolatedFallback(const fs::path &root, const std::string &prefix)
{
	std::error_code ec;
	fs::path fallback = root / ("." + prefix + ".failed-" + UniqueToken());
	if (!EnsurePrivateDirectory(fallback, ec))
	{
		fallback = fs::temp_directory_path(ec) /
			("mt-settings-" + prefix + "-" + UniqueToken());
		EnsurePrivateDirectory(fallback, ec);
	}
	LOGError("Settings migration using isolated fallback '%s'", Utf8(fallback).c_str());
	return WithTrailingSeparator(fallback);
}
}

bool MT_CopySettingsTree(const MTSettingsMigrationContext *context,
	MTSettingsExcludePredicate exclude, void *userData, MTSettingsCopyError *error)
{
	if (!context || !context->sourcePath || !context->destinationPath)
		return true;
#if defined(_WIN32)
	fs::path source = fs::path(
		std::u8string(reinterpret_cast<const char8_t *>(context->sourcePath)));
	fs::path destination = fs::path(
		std::u8string(reinterpret_cast<const char8_t *>(context->destinationPath)));
#else
	fs::path source(context->sourcePath);
	fs::path destination(context->destinationPath);
#endif
	std::error_code ec;
	fs::recursive_directory_iterator it(source, fs::directory_options::none, ec), end;
	for (; !ec && it != end; it.increment(ec))
	{
		fs::path relative = it->path().lexically_relative(source);
		std::string relativeUtf8 = Utf8(relative.generic_string());
		fs::file_status status = it->symlink_status(ec);
		if (ec) break;
		bool directory = fs::is_directory(status);
		if ((context->sourceIsLegacy &&
			 relative.begin() != relative.end() &&
			 IsEngineEntry(Utf8(*relative.begin()))) ||
			(exclude && exclude(relativeUtf8.c_str(), directory, userData)))
		{
			if (directory) it.disable_recursion_pending();
			continue;
		}
		if (fs::is_symlink(status) ||
			(!directory && !fs::is_regular_file(status)))
		{
			if (directory) it.disable_recursion_pending();
			LOGD("Skipping unsafe settings entry '%s'", relativeUtf8.c_str());
			continue;
		}
		fs::path output = destination / relative;
		if (directory)
			fs::create_directory(output, ec);
		else
		{
			fs::create_directories(output.parent_path(), ec);
			if (!ec)
				fs::copy_file(it->path(), output, fs::copy_options::none, ec);
			if (!ec)
			{
				fs::permissions(output, fs::perms::owner_write,
					fs::perm_options::add, ec);
			}
		}
		if (ec) break;
	}
	if (ec && error)
	{
		error->relativePath = it == end ? std::string() :
			Utf8(it->path().lexically_relative(source));
		error->error = ec;
	}
	return !ec;
}

fs::path MT_ResolveSettingsDirectory(const fs::path &applicationRoot)
{
	std::error_code ec;
	EnsurePrivateDirectory(applicationRoot, ec);
	const char *identityText = MT_GetSettingsReleaseIdentity();
	if (!identityText || !identityText[0])
		return WithTrailingSeparator(applicationRoot);

	Identity target;
	if (!ParseIdentity(identityText, target))
	{
		LOGError("Invalid settings release identity '%s'", identityText);
		return IsolatedFallback(applicationRoot, "invalid-identity");
	}

	LOGM("Versioned settings enabled: target=%s", identityText);
	fs::path destination = applicationRoot / target.text;
	if (ReadMarker(destination, target))
		return WithTrailingSeparator(destination);

	if (fs::exists(destination, ec))
	{
		fs::path quarantine = applicationRoot /
			("." + target.text + ".incomplete-" + UniqueToken());
		fs::rename(destination, quarantine, ec);
		if (ec)
		{
			LOGError("Could not quarantine incomplete settings '%s': %d",
				Utf8(destination).c_str(), ec.value());
			return IsolatedFallback(applicationRoot, target.text);
		}
	}

	fs::path source;
	std::string sourceIdentity;
	Identity best;
	bool haveBest = false;
	for (fs::directory_iterator it(applicationRoot, ec), end;
		!ec && it != end; it.increment(ec))
	{
		Identity candidate;
		if (!it->is_directory(ec) ||
			!ParseIdentity(Utf8(it->path().filename()), candidate) ||
			candidate.text == target.text || CompareVersion(candidate, target) > 0 ||
			(target.channel == "stable" && candidate.channel != "stable") ||
			!ReadMarker(it->path(), candidate))
			continue;
		int order = haveBest ? CompareVersion(candidate, best) : 1;
		if (!haveBest || order > 0 ||
			(order == 0 && candidate.channel == "unstable" &&
			 best.channel == "stable"))
		{
			best = candidate;
			source = it->path();
			sourceIdentity = candidate.text;
			haveBest = true;
		}
	}
	bool sourceIsLegacy = false;
	if (!haveBest && LegacyExists(applicationRoot))
	{
		source = applicationRoot;
		sourceIsLegacy = true;
	}

	fs::path staging = applicationRoot /
		("." + target.text + ".migrating-" + UniqueToken());
	if (!EnsurePrivateDirectory(staging, ec))
		return IsolatedFallback(applicationRoot, target.text);
	std::string sourcePath = source.empty() ? std::string() :
		Utf8(WithTrailingSeparator(source));
	std::string stagingPath = Utf8(WithTrailingSeparator(staging));
	MTSettingsMigrationContext context = {
		source.empty() ? nullptr : sourcePath.c_str(), stagingPath.c_str(),
		sourceIdentity.empty() ? nullptr : sourceIdentity.c_str(),
		target.text.c_str(), sourceIsLegacy
	};

	MTSettingsMigrationResult result = MTSettingsMigrationResult::Failed;
	try { result = MT_MigrateSettings(&context); }
	catch (...) { result = MTSettingsMigrationResult::Failed; }
	const char *sourceKind = sourceIsLegacy ? "legacy" :
		(source.empty() ? "none" : "versioned");
	if (result == MTSettingsMigrationResult::StartClean)
	{
		fs::remove_all(staging, ec);
		if (!ec) EnsurePrivateDirectory(staging, ec);
		sourceKind = "none";
		sourceIdentity.clear();
	}
	if (result != MTSettingsMigrationResult::Failed && !ec &&
		ValidateTree(staging, ec) &&
		WriteMarker(staging, target, sourceKind, sourceIdentity.c_str(), ec))
	{
		fs::rename(staging, destination, ec);
		if (!ec)
			return WithTrailingSeparator(destination);
		if (ReadMarker(destination, target))
		{
			std::error_code ignored;
			fs::remove_all(staging, ignored);
			return WithTrailingSeparator(destination);
		}
	}

	LOGError("Settings migration for '%s' failed at '%s': %d",
		target.text.c_str(), Utf8(staging).c_str(), ec.value());
	fs::path failed = applicationRoot /
		("." + target.text + ".failed-" + UniqueToken());
	std::error_code ignored;
	fs::rename(staging, failed, ignored);
	return IsolatedFallback(applicationRoot, target.text);
}
