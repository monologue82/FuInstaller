// FuInstaller - core: resolve latest FuFumidi release + portable install pipeline
#pragma once
#include <string>
#include <functional>

enum class Source { GitHub = 0, CNB = 1 };
// Where Python (pip) dependencies come from when the bundled runtime is missing something.
enum class DepsSource { CN = 0, Global = 1 };

struct ReleaseInfo
{
	bool valid = false;
	Source source = Source::GitHub;
	std::wstring version;    // e.g. 7.0.0
	std::wstring tag;        // e.g. v7.0.0
	std::wstring published;  // e.g. 2026-12-16 (may be empty for CNB)
	std::wstring assetName;  // FuFumidi-7.0.0-win-x64-unpacked.zip
	std::wstring assetUrl;
	unsigned long long assetSize = 0;
	std::wstring note; // e.g. fallback notice shown in the UI
};

struct InstallCallbacks
{
	std::function<void(const std::wstring& phaseTitle)> onStage; // phase changes (download / extract / verify / finish)
	std::function<void(const std::wstring& status)> onStatus;    // live detail line (updated often)
	std::function<void(int permille)> onProgress; // 0..1000 overall
	std::function<bool()> isCanceled;
};

struct InstallOutcome
{
	bool ok = false;
	bool canceled = false;
	std::wstring error;
	std::wstring installDir;
	bool upgraded = false;           // an existing install was replaced (upgrade / reinstall / downgrade)
	std::wstring previousVersion;    // version found in the target dir before the upgrade (may be empty)
};

// Queries the selected source for the newest FuFumidi release and its portable (unpacked) zip asset.
// Nothing is hard-coded: version/tag/asset name all come from the release metadata.
bool ResolveLatest(Source src, ReleaseInfo& out, std::wstring& err);

// Downloads (resumable) + extracts + verifies + writes metadata + creates desktop shortcut.
InstallOutcome RunInstall(const ReleaseInfo& rel, const std::wstring& targetDir, DepsSource depsSource, const InstallCallbacks& cb);

// Dev / test hooks (command line only, see main.cpp)
void SetDevLocalZip(const std::wstring& path);
void SetDevSkipVersion(bool skip);

// UI helpers
std::wstring NormalizeInstallPath(const std::wstring& input);
std::wstring DefaultInstallDir();
std::wstring InstalledVersionIn(const std::wstring& dir);
// Numeric dotted-version compare: -1 if a < b, 0 if equal, 1 if a > b.
int CompareVersions(const std::wstring& a, const std::wstring& b);
// Recursive delete helper (used by the detached "--rm-dir" cleanup mode).
void RemoveDirTree(const std::wstring& dir);
bool LaunchInstalled(const std::wstring& dir, std::wstring& err);
bool DirLooksOccupied(const std::wstring& dir);
