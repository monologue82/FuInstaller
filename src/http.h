// FuInstaller - minimal WinHTTP wrapper (text GET + resumable file download)
#pragma once
#include <string>
#include <functional>
#include <windows.h>

using HttpProgressFn = std::function<void(unsigned long long got, unsigned long long total)>;
using HttpCancelFn = std::function<bool()>;
using HttpNoticeFn = std::function<void(const std::wstring& msg)>; // transient progress notices (throttling / retries)

struct HttpTextResult
{
	bool ok = false;
	int status = 0;
	std::string body;
	std::wstring error;
};

struct HttpDownloadResult
{
	bool ok = false;
	bool canceled = false;
	std::wstring error;
	unsigned long long size = 0;
	bool fallback = false; // internal: ranged/multi download unsupported -> use single stream
};

HttpTextResult HttpGetText(const std::wstring& url, const std::wstring& acceptHeader, int timeoutMs = 20000);
HttpDownloadResult HttpDownloadFile(const std::wstring& url, const std::wstring& destPath,
	const HttpProgressFn& progress, const HttpCancelFn& canceled, const HttpNoticeFn& notice = {});
std::wstring HttpErrorText(DWORD err);
