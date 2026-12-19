// FuInstaller - zip extraction implementation
#include "zipx.h"
#include "strutil.h"
#include "miniz.h"
#include <windows.h>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>
#include <algorithm>
#include <cstring>

namespace
{
	std::wstring LongPath(const std::wstring& p)
	{
		if (p.size() >= 240 && p.compare(0, 4, L"\\\\?\\") != 0 && p.size() > 2 && p[1] == L':')
			return L"\\\\?\\" + p;
		return p;
	}

	bool IsDirExisting(const std::wstring& path)
	{
		DWORD a = GetFileAttributesW(LongPath(path).c_str());
		return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
	}

	bool EnsureDir(const std::wstring& path)
	{
		if (path.empty()) return false;
		if (IsDirExisting(path)) return true;
		// create component by component (skip drive prefix "X:")
		size_t start = 0;
		if (path.size() >= 2 && path[1] == L':') start = 2;
		for (size_t i = start + 1; i <= path.size(); ++i)
		{
			if (i == path.size() || path[i] == L'\\' || path[i] == L'/')
			{
				std::wstring part = path.substr(0, i);
				if (part.empty() || part == L"\\" || (part.size() == 3 && part[1] == L':')) continue;
				if (!CreateDirectoryW(LongPath(part).c_str(), nullptr))
				{
					DWORD e = GetLastError();
					if (e != ERROR_ALREADY_EXISTS || !IsDirExisting(part)) return false;
				}
			}
		}
		return IsDirExisting(path);
	}

	size_t ZipReadAt(void* opaque, mz_uint64 ofs, void* buf, size_t n)
	{
		HANDLE h = (HANDLE)opaque;
		OVERLAPPED ov = {};
		ov.Offset = (DWORD)(ofs & 0xFFFFFFFFULL);
		ov.OffsetHigh = (DWORD)(ofs >> 32);
		DWORD rd = 0;
		if (!ReadFile(h, buf, (DWORD)n, &rd, &ov)) return 0;
		return rd;
	}

	struct Shared
	{
		std::wstring zipPath;
		std::wstring destDir;
		const ExtractCallbacks* cb = nullptr;
		mz_uint total = 0;
		mz_uint chunkSize = 256;
		std::atomic<mz_uint> nextChunk{ 0 };
		std::atomic<int> done{ 0 };
		std::atomic<bool> failed{ false };
		std::atomic<bool> canceled{ false };
		std::mutex mtx;
		std::wstring err;
		std::mutex cbMtx;

		void Fail(const std::wstring& m)
		{
			if (failed.exchange(true)) return;
			std::lock_guard<std::mutex> lk(mtx);
			err = m;
		}
		bool Canceled()
		{
			if (canceled.load()) return true;
			if (cb && cb->isCanceled && cb->isCanceled())
			{
				canceled.store(true);
				return true;
			}
			return false;
		}
	};

	// Returns relative path with backslashes, or empty string + bad=true when entry is unsafe.
	std::wstring SafeRelPath(const wchar_t* name, bool& bad)
	{
		bad = false;
		std::wstring s(name);
		for (auto& c : s) if (c == L'/') c = L'\\';
		while (!s.empty() && s[0] == L'\\') s.erase(s.begin());
		if (s.empty()) return {};
		if (s.size() >= 2 && s[1] == L':') { bad = true; return {}; }
		std::wstring out;
		size_t i = 0;
		while (i < s.size())
		{
			size_t j = s.find(L'\\', i);
			if (j == std::wstring::npos) j = s.size();
			std::wstring comp = s.substr(i, j - i);
			i = j + 1;
			if (comp.empty() || comp == L".") continue;
			if (comp == L"..") { bad = true; return {}; }
			for (wchar_t c : comp)
			{
				if (c < 32 || c == L'<' || c == L'>' || c == L'"' || c == L'|' || c == L'?' || c == L'*')
				{
					bad = true;
					return {};
				}
			}
			if (comp.back() == L'.' || comp.back() == L' ') { bad = true; return {}; }
			if (!out.empty()) out.push_back(L'\\');
			out += comp;
		}
		return out;
	}

	void Worker(Shared* sh, HANDLE hZip, unsigned long long zipSize)
	{
		mz_zip_archive zip;
		memset(&zip, 0, sizeof(zip));
		zip.m_pRead = ZipReadAt;
		zip.m_pIO_opaque = hZip;
		if (!mz_zip_reader_init(&zip, zipSize, 0))
		{
			sh->Fail(L"无法读取压缩包（格式无效或文件损坏）");
			return;
		}
		std::vector<char> buf(128 * 1024);
		for (;;)
		{
			if (sh->failed.load() || sh->Canceled()) break;
			mz_uint c = sh->nextChunk.fetch_add(1);
			mz_uint begin = c * sh->chunkSize;
			if (begin >= sh->total) break;
			mz_uint end = begin + sh->chunkSize;
			if (end > sh->total) end = sh->total;
			for (mz_uint idx = begin; idx < end; ++idx)
			{
				if (sh->failed.load() || sh->Canceled()) break;
			if (sh->failed.load() || sh->Canceled()) break;

			mz_zip_archive_file_stat st;
			if (!mz_zip_reader_file_stat(&zip, idx, &st))
			{
				sh->Fail(util::Format(L"读取压缩条目失败（#%u）", idx));
				break;
			}
			if (st.m_is_encrypted)
			{
				sh->Fail(L"压缩包包含加密条目，无法解压");
				break;
			}
			bool bad = false;
			std::wstring rel = SafeRelPath(st.m_filename ? util::Utf8ToWide(st.m_filename).c_str() : L"", bad);
			if (bad)
			{
				sh->Fail(util::Format(L"压缩包包含非法路径：%s", st.m_filename ? util::Utf8ToWide(st.m_filename).c_str() : L"?"));
				break;
			}
			if (!rel.empty())
			{
				std::wstring dest = sh->destDir + L"\\" + rel;
				bool isDir = st.m_is_directory != 0 || (!st.m_filename[0] ? false : st.m_filename[strlen(st.m_filename) - 1] == '/');
				if (isDir)
				{
					if (!EnsureDir(dest))
					{
						sh->Fail(util::Format(L"创建目录失败：%s（%s）", dest.c_str(), util::Win32ErrorText(GetLastError()).c_str()));
						break;
					}
				}
				else
				{
					size_t pos = dest.rfind(L'\\');
					if (pos != std::wstring::npos)
					{
						if (!EnsureDir(dest.substr(0, pos)))
						{
							sh->Fail(util::Format(L"创建目录失败：%s（%s）", dest.substr(0, pos).c_str(), util::Win32ErrorText(GetLastError()).c_str()));
							break;
						}
					}
					HANDLE hOut = CreateFileW(LongPath(dest).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
						FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
					if (hOut == INVALID_HANDLE_VALUE)
					{
						sh->Fail(util::Format(L"写入文件失败：%s（%s）", dest.c_str(), util::Win32ErrorText(GetLastError()).c_str()));
						break;
					}
					bool ok = true;
					std::wstring localErr;
					mz_zip_reader_extract_iter_state* it = mz_zip_reader_extract_iter_new(&zip, idx, 0);
					if (!it)
					{
						ok = false;
						localErr = L"初始化解压失败";
					}
					else
					{
						for (;;)
						{
							size_t n = mz_zip_reader_extract_iter_read(it, buf.data(), buf.size());
							if (n == 0) break;
							DWORD wr = 0;
							if (!WriteFile(hOut, buf.data(), (DWORD)n, &wr, nullptr) || wr != (DWORD)n)
							{
								ok = false;
								localErr = util::Format(L"写入文件失败：%s（%s）", dest.c_str(), util::Win32ErrorText(GetLastError()).c_str());
								break;
							}
						}
						if (!mz_zip_reader_extract_iter_free(it))
						{
							ok = false;
							if (localErr.empty()) localErr = util::Format(L"数据校验失败（CRC 不匹配）：%s", dest.c_str());
						}
					}
					CloseHandle(hOut);
					if (!ok)
					{
						sh->Fail(localErr);
						break;
					}
				}
			}
			int d = ++sh->done;
			if (sh->cb && sh->cb->onProgress && ((d & 31) == 0 || (mz_uint)d == sh->total))
			{
				std::lock_guard<std::mutex> lk(sh->cbMtx);
				sh->cb->onProgress(d, (int)sh->total);
			}
			}
		}
		mz_zip_reader_end(&zip);
	}
}

bool ExtractZipToDir(const std::wstring& zipPath, const std::wstring& destDir,
	const ExtractCallbacks& cb, std::wstring& err)
{
	HANDLE hProbe = CreateFileW(LongPath(zipPath).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	if (hProbe == INVALID_HANDLE_VALUE)
	{
		err = util::Format(L"无法打开压缩包：%s", util::Win32ErrorText(GetLastError()).c_str());
		return false;
	}
	LARGE_INTEGER li;
	GetFileSizeEx(hProbe, &li);
	unsigned long long zipSize = (unsigned long long)li.QuadPart;

	// parse central directory once to get entry count
	Shared sh;
	sh.zipPath = zipPath;
	sh.destDir = destDir;
	sh.cb = &cb;
	{
		mz_zip_archive zip;
		memset(&zip, 0, sizeof(zip));
		zip.m_pRead = ZipReadAt;
		zip.m_pIO_opaque = hProbe;
		if (!mz_zip_reader_init(&zip, zipSize, 0))
		{
			CloseHandle(hProbe);
			err = L"压缩包无法解析（下载文件可能不完整或已损坏）";
			return false;
		}
		sh.total = mz_zip_reader_get_num_files(&zip);
		mz_zip_reader_end(&zip);
	}
	if (sh.total == 0)
	{
		CloseHandle(hProbe);
		err = L"压缩包为空";
		return false;
	}

	unsigned hc = std::thread::hardware_concurrency();
	unsigned nThreads = std::max(2u, std::min(6u, hc ? hc : 4u));
	std::vector<std::thread> threads;
	std::vector<HANDLE> extraHandles;
	for (unsigned t = 0; t < nThreads; ++t)
	{
		HANDLE h = t == 0 ? hProbe : CreateFileW(LongPath(zipPath).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
			OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
		if (h == INVALID_HANDLE_VALUE) continue;
		if (t != 0) extraHandles.push_back(h);
		threads.emplace_back([&sh, h, zipSize]() { Worker(&sh, h, zipSize); });
	}
	for (auto& th : threads) th.join();
	for (HANDLE h : extraHandles) CloseHandle(h);
	CloseHandle(hProbe);

	if (sh.failed.load())
	{
		std::lock_guard<std::mutex> lk(sh.mtx);
		err = sh.err.empty() ? L"解压失败" : sh.err;
		return false;
	}
	if (sh.canceled.load())
	{
		err = L"已取消";
		return false;
	}
	if (sh.done.load() != (int)sh.total)
	{
		err = util::Format(L"解压未完成（%d / %u）", sh.done.load(), sh.total);
		return false;
	}
	return true;
}
