// FuInstaller - minimal WinHTTP wrapper implementation
#include "http.h"
#include "strutil.h"
#include <winhttp.h>
#include <vector>
#include <cstdlib>
#include <atomic>
#include <thread>
#include <mutex>
#include <chrono>
#include <sstream>
#include <algorithm>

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

	HINTERNET OpenSession(bool noProxy = false)
	{
		HINTERNET s = nullptr;
		if (!noProxy)
		{
			s = WinHttpOpen(L"FuInstaller/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
				WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
			if (!s)
				s = WinHttpOpen(L"FuInstaller/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
					WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
		}
		else
		{
			s = WinHttpOpen(L"FuInstaller/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
				WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
		}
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
		// Loopback targets (local mirrors / tests) must never go through the system proxy.
		std::wstring hostLower = util::ToLower(hostName);
		bool loopback = (hostLower == L"localhost" || hostLower == L"::1" || hostLower.compare(0, 4, L"127.") == 0);
		rc.session = OpenSession(loopback);
		if (!rc.session) { err = util::Format(L"初始化网络失败：%s", util::Win32ErrorText(GetLastError()).c_str()); return false; }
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

	// Retry-After header (delta-seconds form). Returns milliseconds clamped to 30 s; 0 if absent.
	unsigned long QueryRetryAfterMs(HINTERNET req)
	{
		wchar_t buf[128] = { 0 };
		DWORD len = sizeof(buf);
		if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_CUSTOM, L"Retry-After", buf, &len, WINHTTP_NO_HEADER_INDEX))
			return 0;
		wchar_t* end = nullptr;
		unsigned long sec = wcstoul(buf, &end, 10);
		if (!end || end == buf) return 0;
		if (sec > 30) sec = 30;
		return sec * 1000UL;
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

static HttpDownloadResult HttpDownloadSingle(const std::wstring& url, const std::wstring& destPath,
	const HttpProgressFn& progress, const HttpCancelFn& canceled, const HttpNoticeFn& notice)
{
	HttpDownloadResult res;
	for (int attempt = 0; attempt < 8; ++attempt)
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
			unsigned long ra = QueryRetryAfterMs(rc.req);
			CloseHandle(hFile);
			bool retryable = (status == 408 || status == 429 || status == 503 || status >= 500);
			if (retryable && attempt < 7)
			{
				unsigned long delay = ra ? ra : std::min<unsigned long>(15000, 800UL << std::min(attempt, 4));
				if (notice)
					notice(status == 429 ? L"服务器限流（HTTP 429），等待后重试…"
						: util::Format(L"服务器返回 HTTP %d，等待后重试…", status));
				ULONGLONG until = GetTickCount64() + delay;
				while (GetTickCount64() < until)
				{
					if (canceled && canceled()) { res.canceled = true; res.error = L"已取消"; return res; }
					Sleep(100);
				}
				continue;
			}
			res.error = (status == 429) ? std::wstring(L"服务器返回 HTTP 429（请求过多被限流），请稍后重试")
				: util::Format(L"服务器返回 HTTP %d", status);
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
	if (res.error.empty()) res.error = L"未知网络错误";
	return res;
}

// ---------------------------------------------------------------- segmented multi-thread download

namespace
{
	// Content-Range: bytes 0-0/975604822  -> total
	bool ParseContentRangeTotal(HINTERNET req, unsigned long long& total)
	{
		wchar_t buf[160] = { 0 };
		DWORD len = sizeof(buf);
		if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_RANGE, WINHTTP_HEADER_NAME_BY_INDEX, buf, &len, WINHTTP_NO_HEADER_INDEX))
			return false;
		std::wstring s(buf);
		size_t slash = s.rfind(L'/');
		if (slash == std::wstring::npos) return false;
		std::wstring t = s.substr(slash + 1);
		if (t.empty() || t == L"*") return false;
		wchar_t* endp = nullptr;
		unsigned long long v = wcstoull(t.c_str(), &endp, 10);
		if (!endp || *endp != 0 || v == 0) return false;
		total = v;
		return true;
	}

	void SaveDownloadState(const std::wstring& statePath, unsigned long long total, unsigned long long chunkSize,
		const std::vector<unsigned char>& done)
	{
		std::string s = "FUFI1\n";
		s += std::to_string(total) + " " + std::to_string(chunkSize) + " " + std::to_string(done.size()) + "\n";
		for (size_t i = 0; i < done.size(); ++i)
		{
			if (!done[i]) continue;
			s += std::to_string(i);
			s += ' ';
		}
		s += "\n";
		std::wstring tmp = statePath + L".tmp";
		HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (h == INVALID_HANDLE_VALUE) return;
		DWORD wr = 0;
		WriteFile(h, s.data(), (DWORD)s.size(), &wr, nullptr);
		CloseHandle(h);
		MoveFileExW(tmp.c_str(), statePath.c_str(), MOVEFILE_REPLACE_EXISTING);
	}

	// 16 connections x 8 MiB work-stealing chunks. Each worker writes its chunk at its absolute
	// offset into a pre-allocated .part file; completed chunks are recorded in a small .state
	// sidecar so an interrupted run resumes where it stopped (also seeds from a contiguous
	// prefix left behind by the previous single-stream downloader).
	HttpDownloadResult HttpDownloadMulti(const std::wstring& url, const std::wstring& destPath,
		unsigned long long total, const HttpProgressFn& progress, const HttpCancelFn& canceled, const HttpNoticeFn& notice)
	{
		HttpDownloadResult res;
		const unsigned long long kChunkSize = 8ULL * 1024 * 1024;
		const int kThreads = 16;
		const int chunkCount = (int)((total + kChunkSize - 1) / kChunkSize);
		const std::wstring statePath = destPath + L".state";
		std::vector<unsigned char> done((size_t)chunkCount, 0);

		// ---- resume / pre-allocate ----
		HANDLE hFile = CreateFileW(destPath.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
			nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (hFile == INVALID_HANDLE_VALUE)
		{
			res.error = util::Format(L"无法写入缓存文件：%s", util::Win32ErrorText(GetLastError()).c_str());
			return res;
		}
		LARGE_INTEGER existing = {};
		GetFileSizeEx(hFile, &existing);
		unsigned long long curSize = (unsigned long long)existing.QuadPart;

		bool loadedState = false;
		{
			HANDLE hs = CreateFileW(statePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (hs != INVALID_HANDLE_VALUE)
			{
				LARGE_INTEGER sz = {};
				GetFileSizeEx(hs, &sz);
				if (sz.QuadPart > 0 && sz.QuadPart < 1024 * 1024 && curSize == total)
				{
					std::string txt((size_t)sz.QuadPart, '\0');
					DWORD got = 0;
					if (ReadFile(hs, txt.data(), (DWORD)txt.size(), &got, nullptr) && got == txt.size())
					{
						std::istringstream iss(txt);
						std::string magic;
						unsigned long long stTotal = 0, stChunk = 0;
						int stCount = 0;
						if ((iss >> magic >> stTotal >> stChunk >> stCount) && magic == "FUFI1"
							&& stTotal == total && stChunk == kChunkSize && stCount == chunkCount)
						{
							int idx = 0;
							bool okParse = true;
							while (iss >> idx)
							{
								if (idx < 0 || idx >= chunkCount) { okParse = false; break; }
								done[(size_t)idx] = 1;
							}
							if (okParse) loadedState = true;
						}
					}
				}
				CloseHandle(hs);
			}
		}
		if (!loadedState)
		{
			if (curSize > 0 && curSize < total)
			{
				// Seed from the contiguous prefix of the old single-stream downloader.
				int full = (int)(curSize / kChunkSize);
				if (full > chunkCount) full = chunkCount;
				for (int i = 0; i < full; ++i) done[(size_t)i] = 1;
			}
			else if (curSize > total)
			{
				LARGE_INTEGER zero = {}; zero.QuadPart = 0;
				SetFilePointerEx(hFile, zero, nullptr, FILE_BEGIN);
				SetEndOfFile(hFile);
			}
			LARGE_INTEGER endPos = {};
			endPos.QuadPart = (LONGLONG)total;
			SetFilePointerEx(hFile, endPos, nullptr, FILE_BEGIN);
			if (!SetEndOfFile(hFile))
			{
				res.error = util::Format(L"无法预分配缓存文件（需要 %s 可用空间）：%s",
					util::SizeText(total).c_str(), util::Win32ErrorText(GetLastError()).c_str());
				CloseHandle(hFile);
				return res;
			}
			SaveDownloadState(statePath, total, kChunkSize, done);
		}
		CloseHandle(hFile);

		unsigned long long doneBytes = 0;
		for (int i = 0; i < chunkCount; ++i)
		{
			if (!done[(size_t)i]) continue;
			doneBytes += (i == chunkCount - 1) ? (total - (unsigned long long)i * kChunkSize) : kChunkSize;
		}

		struct Shared
		{
			std::wstring url, destPath, statePath, err;
			unsigned long long total = 0, chunkSize = 0;
			int chunkCount = 0;
			std::atomic<int> nextChunk{ 0 };
			std::atomic<unsigned long long> inflight{ 0 };
			std::atomic<unsigned long long> doneBytes{ 0 };
			std::atomic<int> active{ 0 };
			std::atomic<bool> failed{ false };
			std::atomic<bool> canceled{ false };
			std::atomic<bool> rangeUnsupported{ false };
			// adaptive throttling (HTTP 429 / 503)
			HttpNoticeFn notice;
			std::atomic<int> limit{ 12 };                 // current concurrency cap (grows to kThreads)
			std::atomic<int> activeReqs{ 0 };
			std::atomic<unsigned long long> pauseUntil{ 0 }; // GetTickCount64() deadline shared by all workers
			std::atomic<unsigned long long> lastNoticeMs{ 0 };
			std::atomic<int> okStreak{ 0 };
			std::mutex mtx;
			std::vector<unsigned char> done;
		} sh;
		sh.url = url; sh.destPath = destPath; sh.statePath = statePath;
		sh.notice = notice;
		sh.total = total; sh.chunkSize = kChunkSize; sh.chunkCount = chunkCount;
		sh.done = done;
		sh.doneBytes.store(doneBytes);

		auto notify = [&sh](const std::wstring& msg)
		{
			ULONGLONG now = GetTickCount64();
			ULONGLONG prev = sh.lastNoticeMs.load();
			if (now - prev < 1500) return;
			if (!sh.lastNoticeMs.compare_exchange_strong(prev, now)) return;
			if (sh.notice) sh.notice(msg);
		};

		// Waits for the global throttle pause and an adaptive concurrency permit.
		auto acquirePermit = [&sh]() -> bool
		{
			for (;;)
			{
				if (sh.failed.load() || sh.canceled.load()) return false;
				ULONGLONG now = GetTickCount64();
				ULONGLONG pu = sh.pauseUntil.load();
				if (pu > now)
				{
					ULONGLONG wait = pu - now;
					Sleep((DWORD)(wait > 100 ? 100 : wait));
					continue;
				}
				int lim = sh.limit.load();
				int cur = sh.activeReqs.load();
				if (cur >= lim) { Sleep(25); continue; }
				if (sh.activeReqs.compare_exchange_weak(cur, cur + 1)) return true;
			}
		};

		auto worker = [&]()
		{
			for (;;)
			{
				if (sh.failed.load() || sh.canceled.load()) break;
				int ci = sh.nextChunk.fetch_add(1);
				if (ci >= sh.chunkCount) break;
				{
					std::lock_guard<std::mutex> lk(sh.mtx);
					if (sh.done[(size_t)ci]) continue;
				}
				const unsigned long long start = (unsigned long long)ci * sh.chunkSize;
				unsigned long long end = start + sh.chunkSize - 1;
				if (end >= sh.total) end = sh.total - 1;
				const unsigned long long expected = end - start + 1;
				bool chunkOk = false;
				bool abortChunk = false;
				for (int attempt = 0; attempt < 14 && !chunkOk && !abortChunk; ++attempt)
				{
					if (sh.failed.load() || sh.canceled.load()) break;
					if (attempt > 0 && sh.pauseUntil.load() == 0) Sleep(150 * attempt);
					if (!acquirePermit()) break;
					struct PermitGuard
					{
						std::atomic<int>* a;
						~PermitGuard() { a->fetch_sub(1); }
					} permit{ &sh.activeReqs };
					(void)permit;

					RequestContext rc;
					std::wstring oerr;
					if (!OpenUrl(rc, sh.url, oerr))
					{
						std::lock_guard<std::mutex> lk(sh.mtx);
						sh.err = oerr;
						continue;
					}
					std::wstring headers = util::Format(L"Accept: */*\r\nRange: bytes=%llu-%llu\r\n", start, end);
					if (!WinHttpSendRequest(rc.req, headers.c_str(), (DWORD)headers.size(), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
						!WinHttpReceiveResponse(rc.req, nullptr))
					{
						DWORD e = GetLastError();
						std::lock_guard<std::mutex> lk(sh.mtx);
						sh.err = HttpErrorText(e);
						continue;
					}
					int status = 0;
					QueryStatus(rc.req, status);
					if (status == 200 && sh.chunkCount > 1)
					{
						sh.rangeUnsupported.store(true);
						sh.failed.store(true);
						break;
					}
					if (status != 206 && !(status == 200 && sh.chunkCount == 1))
					{
						unsigned long ra = QueryRetryAfterMs(rc.req);
						if (status == 429 || status == 503)
						{
							// Back off globally: halve concurrency (down to 2) and pause every worker for
							// Retry-After (or a short default) so the burst truly stops instead of retrying
							// into the rate limiter.
							int lim = sh.limit.load();
							int target = std::max(2, lim / 2);
							while (target < lim && !sh.limit.compare_exchange_weak(lim, target)) {}
							unsigned long delay = ra ? ra : (status == 429 ? 1500UL : 800UL);
							if (delay > 30000) delay = 30000;
							delay += (unsigned long)(GetTickCount64() % 300);
							ULONGLONG until = GetTickCount64() + delay;
							ULONGLONG prev = sh.pauseUntil.load();
							while (until > prev && !sh.pauseUntil.compare_exchange_weak(prev, until)) {}
							{
								std::lock_guard<std::mutex> lk(sh.mtx);
								if (status == 429)
									sh.err = L"服务器返回 HTTP 429（请求过多被限流），请稍后重试";
								else
									sh.err = util::Format(L"服务器返回 HTTP %d，请稍后重试", status);
							}
							notify(status == 429 ? L"服务器限流（HTTP 429），已自动降低并发并等待重试"
								: L"服务器繁忙（HTTP 503），等待后重试");
							continue;
						}
						{
							std::lock_guard<std::mutex> lk(sh.mtx);
							sh.err = util::Format(L"服务器返回 HTTP %d", status);
						}
						if ((status >= 400 && status < 500) || attempt >= 4) abortChunk = true;
						continue;
					}
					unsigned long long clen = QueryContentLength(rc.req);
					if (clen && clen != expected)
					{
						std::lock_guard<std::mutex> lk(sh.mtx);
						sh.err = L"服务器返回的分段长度不一致";
						continue;
					}
					HANDLE hw = CreateFileW(sh.destPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
						nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
					if (hw == INVALID_HANDLE_VALUE)
					{
						std::lock_guard<std::mutex> lk(sh.mtx);
						sh.err = util::Format(L"无法写入缓存文件：%s", util::Win32ErrorText(GetLastError()).c_str());
						sh.failed.store(true);
						break;
					}
					LARGE_INTEGER pos = {};
					pos.QuadPart = (LONGLONG)start;
					SetFilePointerEx(hw, pos, nullptr, FILE_BEGIN);
					std::vector<char> buf(256 * 1024);
					unsigned long long got = 0;
					bool ioOk = true;
					while (got < expected)
					{
						if (sh.canceled.load() || sh.failed.load()) { ioOk = false; break; }
						DWORD want = (DWORD)std::min<unsigned long long>(buf.size(), expected - got);
						DWORD rd = 0;
						if (!WinHttpReadData(rc.req, buf.data(), want, &rd))
						{
							DWORD e = GetLastError();
							std::lock_guard<std::mutex> lk(sh.mtx);
							sh.err = HttpErrorText(e);
							ioOk = false;
							break;
						}
						if (rd == 0)
						{
							std::lock_guard<std::mutex> lk(sh.mtx);
							sh.err = L"连接中断（分段数据不完整）";
							ioOk = false;
							break;
						}
						DWORD wr = 0;
						if (!WriteFile(hw, buf.data(), rd, &wr, nullptr) || wr != rd)
						{
							std::lock_guard<std::mutex> lk(sh.mtx);
							sh.err = util::Format(L"写入缓存文件失败：%s", util::Win32ErrorText(GetLastError()).c_str());
							ioOk = false;
							sh.failed.store(true);
							break;
						}
						got += rd;
						sh.inflight.fetch_add(rd);
					}
					CloseHandle(hw);
					if (ioOk && got == expected)
					{
						chunkOk = true;
						sh.doneBytes.fetch_add(expected);
						sh.inflight.fetch_sub(got);
						{
							std::lock_guard<std::mutex> lk(sh.mtx);
							sh.done[(size_t)ci] = 1;
							SaveDownloadState(sh.statePath, sh.total, sh.chunkSize, sh.done);
						}
						// gradually restore concurrency after sustained success
						if (sh.okStreak.fetch_add(1) + 1 >= 6)
						{
							sh.okStreak.store(0);
							int lim = sh.limit.load();
							if (lim < kThreads) sh.limit.compare_exchange_strong(lim, lim + 1);
						}
					}
					else
					{
						sh.inflight.fetch_sub(got);
					}
				}
				if (!chunkOk)
				{
					if (!sh.canceled.load() && !sh.rangeUnsupported.load())
					{
						sh.failed.store(true);
						std::lock_guard<std::mutex> lk(sh.mtx);
						if (sh.err.empty()) sh.err = L"分段重试后仍失败";
					}
					break;
				}
			}
			sh.active.fetch_sub(1);
		};

		const int nThreads = std::min(kThreads, std::max(1, chunkCount));
		sh.active.store(nThreads);
		std::vector<std::thread> threads;
		threads.reserve((size_t)nThreads);
		for (int i = 0; i < nThreads; ++i)
		{
			threads.emplace_back(worker);
			if (i + 1 < nThreads) Sleep(20); // stagger connections a little to avoid a burst
		}

		auto lastReport = std::chrono::steady_clock::now();
		unsigned long long lastGot = 0;
		for (;;)
		{
			unsigned long long got = sh.doneBytes.load() + sh.inflight.load();
			if (got > total) got = total;
			auto now = std::chrono::steady_clock::now();
			bool allDone = sh.active.load() == 0;
			double since = std::chrono::duration<double>(now - lastReport).count();
			if (progress && ((got != lastGot && since >= 0.1) || allDone))
			{
				progress(got, total);
				lastReport = now;
				lastGot = got;
			}
			if (allDone) break;
			if (canceled && canceled() && !sh.canceled.load())
				sh.canceled.store(true);
			Sleep(40);
		}
		for (auto& t : threads) t.join();

		unsigned long long finalGot = sh.doneBytes.load();
		if (progress) progress(finalGot, total);

		if (sh.canceled.load())
		{
			res.canceled = true;
			res.error = L"已取消";
			return res;
		}
		if (sh.rangeUnsupported.load())
		{
			res.fallback = true;
			SilentRemove(destPath);
			SilentRemove(statePath);
			return res;
		}
		if (sh.failed.load() || finalGot != total)
		{
			std::lock_guard<std::mutex> lk(sh.mtx);
			res.error = !sh.err.empty() ? sh.err
				: util::Format(L"下载不完整（%s / %s）", util::SizeText(finalGot).c_str(), util::SizeText(total).c_str());
			return res;
		}
		SilentRemove(statePath);
		res.ok = true;
		res.size = total;
		return res;
	}
}

HttpDownloadResult HttpDownloadFile(const std::wstring& url, const std::wstring& destPath,
	const HttpProgressFn& progress, const HttpCancelFn& canceled, const HttpNoticeFn& notice)
{
	// Probe Range support + total size, then use the segmented downloader when possible.
	unsigned long long total = 0;
	bool rangeOk = false;
	for (int attempt = 0; attempt < 5 && !rangeOk; ++attempt)
	{
		RequestContext rc;
		std::wstring err;
		if (!OpenUrl(rc, url, err))
		{
			if (attempt < 4) Sleep(300 * (attempt + 1));
			continue;
		}
		std::wstring headers = L"Accept: */*\r\nRange: bytes=0-0\r\n";
		if (!WinHttpSendRequest(rc.req, headers.c_str(), (DWORD)headers.size(), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
			!WinHttpReceiveResponse(rc.req, nullptr))
		{
			if (attempt < 4) Sleep(300 * (attempt + 1));
			continue;
		}
		int status = 0;
		QueryStatus(rc.req, status);
		if (status == 206 && ParseContentRangeTotal(rc.req, total))
		{
			rangeOk = true;
			break;
		}
		if (status == 429 || status == 503 || status == 408 || status >= 500)
		{
			unsigned long ra = QueryRetryAfterMs(rc.req);
			unsigned long delay = ra ? ra : (status == 429 ? 1500UL : 800UL);
			if (notice)
				notice(status == 429 ? L"服务器限流（HTTP 429），等待后重试…"
					: util::Format(L"服务器返回 HTTP %d，等待后重试…", status));
			Sleep(delay);
			continue;
		}
		break;
	}
	if (rangeOk && total > 0)
	{
		HttpDownloadResult mr = HttpDownloadMulti(url, destPath, total, progress, canceled, notice);
		if (!mr.fallback) return mr;
	}
	return HttpDownloadSingle(url, destPath, progress, canceled, notice);
}
