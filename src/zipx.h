// FuInstaller - zip extraction (miniz, multi-threaded, long-path aware)
#pragma once
#include <string>
#include <functional>

struct ExtractCallbacks
{
	std::function<void(int done, int total)> onProgress;
	std::function<bool()> isCanceled;
};

// Extracts every entry of zipPath into destDir. Returns false + err on failure/cancel.
bool ExtractZipToDir(const std::wstring& zipPath, const std::wstring& destDir,
	const ExtractCallbacks& cb, std::wstring& err);
