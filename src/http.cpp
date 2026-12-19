// FuInstaller - minimal WinHTTP wrapper implementation
#include "http.h"
#include "strutil.h"
#include <winhttp.h>
#include <vector>
#include <cstdlib>

#ifndef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
#define WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY 4
#endif

namespace
{
	struct WinHttpHandle
	{
		HINTERNET h = nullptr;
		WinHttpHandle() = default;
		explicit WinHttpHandle(HINTERNET v) : h(v) {}
		WinHttpHandle(const WinHttpHandle&) = delete;
		WinHttpHandle& operator=(const WinHttpHandle&) = delete;
		~WinHttpHandle() { if (h) WinHttpCloseHandle(h); }
		operator HINTERNET() const { return h; }
		bool valid() const { return h != nullptr; }
	};

	HINTERNET OpenSession()
	{
		HINTERNET s = WinHttpOpen(L"FuInstaller/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
			WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
		if (!s)
			s = WinHttpOpen(L"FuInstaller/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
				WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
		if (s)
			WinHttpSetTimeouts(s, 15000, 20000, 20000, 45000);
		return s;
	}

	struct RequestContext
	{
		HINTERNET session = nullptr;
		HINTERNET conn = nullptr;
		HINTERNET req = nullptr;
		~RequestContext()
		{
			if (req) WinHttpCloseHandle(req);
			if (conn) WinHttpCloseHandle(conn);
			if (session) WinHttpCloseHandle(session);
		}
	};

	bool OpenUrl(RequestContext& rc, const std::wstring& url, std::wstring& err)
	{
		rc.session = OpenSession();
		if (!rc.session) { err = util::Format(L"初始化网络失败：%s", util::Win32ErrorText(GetLastError()).c_str()); return false; }
		URL_COMPONENTS uc = {};
		uc.dwStructSize = sizeof(uc);
		std::vector<wchar_t> host(512), path(8192);
		uc.lpszHostName = host.data();
		uc.dwHostNameLength = (DWORD)host.size();
		uc.lpszUrlPath = path.data();
		uc.dwUrlPathLength = (DWORD)path.size();
		if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc))
		{
			err = util::Format(L"无效的网址（%s）", util::Win32ErrorText(GetLastError()).c_str());
			return false;
		}
		std::wstring hostName(uc.lpszHostName, uc.dwHostNameLength);
		std::wstring urlPath(uc.lpszUrlPath, uc.dwUrlPathLength);
		if (urlPath.empty()) urlPath = L"/";
		INTERNET_PORT port = uc.nPort ? uc.nPort : (uc.nScheme == INTERNET_SCHEME_HTTPS ? 443 : 80);
		rc.conn = WinHttpConnect(rc.session, hostName.c_str(), port, 0);
		if (!rc.conn) { err = util::Format(L"连接服务器失败：%s", util::Win32ErrorText(GetLastError()).c_str()); return false; }
		DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
		rc.req = WinHttpOpenRequest(rc.conn, L"GET", urlPath.c_str(), nullptr, WINHTTP_NO_REFERER,
			WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
		if (!rc.req) { err = util::Format(L"创建请求失败：%s", util::Win32ErrorText(GetLastError()).c_str()); return false; }
		DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
		WinHttpSetOption(rc.req, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));
		return true;
	}

	bool QueryStatus(HINTERNET req, int& status)
	{
		DWORD st = 0, len = sizeof(st);
		if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &st, &len, WINHTTP_NO_HEADER_INDEX))
			return false;
		status = (int)st;
		return true;
	}

	unsigned long long QueryContentLength(HINTERNET req)
	{
		unsigned long long cl = 0;
		wchar_t buf[64] = { 0 };
		DWORD len = sizeof(buf);
		if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, buf, &len, WINHTTP_NO_HEADER_INDEX))
		{
			cl = _wtoi64(buf);
		}
		return cl;
	}

	void SilentRemove(const std::wstring& path)
	{
		SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
		DeleteFileW(path.c_str());
	}
}

std::wstring HttpErrorText(DWORD err)
{
	switch (err)
	{
	case ERROR_WINHTTP_TIMEOUT: return L"连接超时";
	case ERROR_WINHTTP_NAME_NOT_RESOLVED: return L"域名解析失败（网络不可用）";
	case ERROR_WINHTTP_CANNOT_CONNECT: return L"无法连接服务器";
	case ERROR_WINHTTP_CONNECTION_ERROR: return L"连接被中断";
	case ERROR_WINHTTP_INVALID_SERVER_RESPONSE: return L"服务器响应异常";
	case ERROR_WINHTTP_SECURE_FAILURE: return L"TLS/证书校验失败";
	case ERROR_WINHTTP_OPERATION_CANCELLED: return L"操作已取消";
	case ERROR_WINHTTP_INVALID_URL: return L"无效网址";
	default: return util::Format(L"网络错误 %lu（%s）", (unsigned long)err, util::Win32ErrorText(err).c_str());
	}
}

HttpTextResult HttpGetText(const std::wstring& url, const std::wstring& acceptHeader, int timeoutMs)
{
	HttpTextResult res;
	RequestContext rc;
	if (!OpenUrl(rc, url, res.error)) return res;
	if (!acceptHeader.empty())
	{
		std::wstring hdr = L"Accept: " + acceptHeader;
		WinHttpAddRequestHeaders(rc.req, hdr.c_str(), (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
	}
	if (timeoutMs > 0) WinHttpSetTimeouts(rc.session, timeoutMs, timeoutMs, timeoutMs, timeoutMs);
	if (!WinHttpSendRequest(rc.req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0))
	{
		res.error = HttpErrorText(GetLastError());
		return res;
	}
	if (!WinHttpReceiveResponse(rc.req, nullptr))
	{
		res.error = HttpErrorText(GetLastError());
		return res;
	}
	QueryStatus(rc.req, res.status);
	std::vector<char> buf(65536);
	for (;;)
	{
		DWORD got = 0;
		if (!WinHttpReadData(rc.req, buf.data(), (DWORD)buf.size(), &got))
		{
			res.error = HttpErrorText(GetLastError());
			return res;
		}
		if (got == 0) break;
		res.body.append(buf.data(), got);
		if (res.body.size() > 32 * 1024 * 1024) { res.error = L"响应内容过大"; return res; }
	}
	res.ok = (res.status >= 200 && res.status < 300);
	if (!res.ok) res.error = util::Format(L"服务器返回 HTTP %d", res.status);
	return res;
}

HttpDownloadResult HttpDownloadFile(const std::wstring& url, const std::wstring& destPath,
	const HttpProgressFn& progress, const HttpCancelFn& canceled)
{
	HttpDownloadResult res;
	for (int attempt = 0; attempt < 2; ++attempt)
	{
		res = HttpDownloadResult();
		HANDLE hFile = CreateFileW(destPath.c_str(), GENERIC_WRITE | GENERIC_READ, FILE_SHARE_READ, nullptr,
			OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
		if (hFile == INVALID_HANDLE_VALUE)
		{
			res.error = util::Format(L"无法写入缓存文件：%s", util::Win32ErrorText(GetLastError()).c_str());
			return res;
		}
		LARGE_INTEGER existing;
		existing.QuadPart = 0;
		GetFileSizeEx(hFile, &existing);
		unsigned long long offset = (unsigned long long)existing.QuadPart;

		RequestContext rc;
		std::wstring err;
		if (!OpenUrl(rc, url, err))
		{
			CloseHandle(hFile);
			res.error = err;
			return res;
		}
		std::wstring headers = L"Accept: */*\r\n";
		if (offset > 0)
			headers += util::Format(L"Range: bytes=%llu-\r\n", offset);
		bool sent = WinHttpSendRequest(rc.req, headers.c_str(), (DWORD)headers.size(), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) != FALSE;
		if (!sent)
		{
			DWORD e = GetLastError();
			CloseHandle(hFile);
			res.error = HttpErrorText(e);
			return res;
		}
		if (!WinHttpReceiveResponse(rc.req, nullptr))
		{
			DWORD e = GetLastError();
			CloseHandle(hFile);
			res.error = HttpErrorText(e);
			return res;
		}
		int status = 0;
		QueryStatus(rc.req, status);
		unsigned long long clen = QueryContentLength(rc.req);

		if (status == 416 && offset > 0)
		{
			// stale partial file -> restart from zero
			CloseHandle(hFile);
			SilentRemove(destPath);
			continue;
		}
		if (status != 200 && status != 206)
		{
			CloseHandle(hFile);
			res.error = util::Format(L"下载失败：服务器返回 HTTP %d", status);
			return res;
		}
		LARGE_INTEGER pos;
		if (status == 206 && offset > 0)
		{
			pos.QuadPart = (LONGLONG)offset;
		}
		else
		{
			offset = 0;
			pos.QuadPart = 0;
			SetFilePointerEx(hFile, pos, nullptr, FILE_BEGIN);
			SetEndOfFile(hFile);
		}
		SetFilePointerEx(hFile, pos, nullptr, FILE_BEGIN);

		unsigned long long total = clen ? clen + offset : 0;
		unsigned long long got = offset;
		if (progress) progress(got, total);

		std::vector<char> buf(256 * 1024);
		for (;;)
		{
			if (canceled && canceled())
			{
				CloseHandle(hFile);
				res.canceled = true;
				res.error = L"已取消";
				return res;
			}
			DWORD rd = 0;
			if (!WinHttpReadData(rc.req, buf.data(), (DWORD)buf.size(), &rd))
			{
				DWORD e = GetLastError();
				CloseHandle(hFile);
				res.error = HttpErrorText(e);
				return res;
			}
			if (rd == 0) break;
			DWORD written = 0;
			if (!WriteFile(hFile, buf.data(), rd, &written, nullptr) || written != rd)
			{
				DWORD e = GetLastError();
				CloseHandle(hFile);
				res.error = util::Format(L"写入缓存文件失败：%s", util::Win32ErrorText(e).c_str());
				return res;
			}
			got += rd;
			if (progress) progress(got, total);
		}
		CloseHandle(hFile);
		if (total && got != total)
		{
			res.error = util::Format(L"下载不完整（%s / %s）", util::SizeText(got).c_str(), util::SizeText(total).c_str());
			return res;
		}
		res.ok = true;
		res.size = got;
		return res;
	}
	if (res.error.empty()) res.error = L"下载失败";
	return res;
}
