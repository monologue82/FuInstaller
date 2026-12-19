// FuInstaller - small string / path helpers (UTF-16 <-> UTF-8, errors, formatting)
#pragma once
#include <string>
#include <vector>
#include <cstdio>
#include <cstdarg>
#include <cwctype>
#include <windows.h>

namespace util
{
	inline std::wstring Format(const wchar_t* fmt, ...)
	{
		wchar_t buf[1024];
		va_list ap;
		va_start(ap, fmt);
		_vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
		va_end(ap);
		return buf;
	}

	inline std::wstring Utf8ToWide(const std::string& s)
	{
		if (s.empty()) return {};
		int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
		if (n <= 0) return {};
		std::wstring w((size_t)n, L'\0');
		MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
		return w;
	}

	inline std::string WideToUtf8(const std::wstring& w)
	{
		if (w.empty()) return {};
		int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
		if (n <= 0) return {};
		std::string s((size_t)n, '\0');
		WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
		return s;
	}

	inline std::wstring Trim(const std::wstring& s)
	{
		size_t a = 0, b = s.size();
		while (a < b && iswspace(s[a])) ++a;
		while (b > a && iswspace(s[b - 1])) --b;
		return s.substr(a, b - a);
	}

	inline std::wstring ToLower(std::wstring s)
	{
		for (auto& c : s) c = (wchar_t)towlower(c);
		return s;
	}

	inline bool EndsWithI(const std::wstring& s, const std::wstring& suffix)
	{
		if (s.size() < suffix.size()) return false;
		return _wcsicmp(s.c_str() + s.size() - suffix.size(), suffix.c_str()) == 0;
	}

	inline std::wstring Win32ErrorText(DWORD err)
	{
		wchar_t* msg = nullptr;
		DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
			nullptr, err, 0, (LPWSTR)&msg, 0, nullptr);
		std::wstring out;
		if (n && msg)
		{
			out.assign(msg, n);
			while (!out.empty() && (out.back() == L'\n' || out.back() == L'\r' || out.back() == L' ')) out.pop_back();
		}
		if (msg) LocalFree(msg);
		if (out.empty()) out = Format(L"错误码 %lu", (unsigned long)err);
		return out;
	}

	inline std::wstring SizeText(unsigned long long bytes)
	{
		if (bytes >= 1073741824ULL) return Format(L"%.2f GB", bytes / 1073741824.0);
		if (bytes >= 1048576ULL) return Format(L"%.1f MB", bytes / 1048576.0);
		if (bytes >= 1024ULL) return Format(L"%.0f KB", bytes / 1024.0);
		return Format(L"%llu B", bytes);
	}

	inline std::wstring DurationText(unsigned long long seconds)
	{
		if (seconds < 60) return Format(L"%llu 秒", seconds);
		return Format(L"%llu 分 %02llu 秒", seconds / 60, seconds % 60);
	}

	inline std::wstring TimeStampLocal()
	{
		SYSTEMTIME st;
		GetLocalTime(&st);
		return Format(L"%04u-%02u-%02u %02u:%02u:%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
	}

	inline std::wstring TimeStampIsoUtc()
	{
		SYSTEMTIME st;
		GetSystemTime(&st);
		return Format(L"%04u-%02u-%02uT%02u:%02u:%02uZ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
	}
}
