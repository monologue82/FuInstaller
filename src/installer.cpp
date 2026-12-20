// FuInstaller - core implementation
#include "installer.h"
#include "strutil.h"
#include "json.h"
#include "http.h"
#include "zipx.h"
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <objbase.h>
#include <tlhelp32.h>
#include <chrono>
#include <vector>
#include <algorithm>
#include <mutex>
#include <atomic>

namespace
{
	const wchar_t* kUnpackedSuffix = L"-win-x64-unpacked.zip";
	const wchar_t* kGithubApiLatest = L"https://api.github.com/repos/qdTXTbp/FuFumidi/releases/latest";
	const wchar_t* kGithubReleases = L"https://github.com/qdTXTbp/FuFumidi/releases";
	const wchar_t* kCnbReleases = L"https://cnb.cool/FuFuCloud-mirror/FuFuMIDI/-/releases?page=1&page_size=100";
	const wchar_t* kCnbDownloadBase = L"https://cnb.cool/FuFuCloud-mirror/FuFuMIDI/-/releases/download/";

	std::wstring LongPath(const std::wstring& p)
	{
		if (p.size() >= 240 && p.compare(0, 4, L"\\\\?\\") != 0 && p.size() > 2 && p[1] == L':')
			return L"\\\\?\\" + p;
		return p;
	}

	bool DirExists(const std::wstring& p)
	{
		if (p.empty()) return false;
		DWORD a = GetFileAttributesW(LongPath(p).c_str());
		return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
	}

	bool FileExists(const std::wstring& p)
	{
		if (p.empty()) return false;
		DWORD a = GetFileAttributesW(LongPath(p).c_str());
		return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
	}

	bool IsDirEmpty(const std::wstring& dir, bool& empty)
	{
		empty = true;
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW(LongPath(dir + L"\\*").c_str(), &fd);
		if (h == INVALID_HANDLE_VALUE) return false;
		do
		{
			if (wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0)
			{
				empty = false;
				break;
			}
		} while (FindNextFileW(h, &fd));
		FindClose(h);
		return true;
	}

	bool EnsureDirRecursive(const std::wstring& path)
	{
		if (path.empty()) return false;
		if (DirExists(path)) return true;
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
					if (e != ERROR_ALREADY_EXISTS || !DirExists(part)) return false;
				}
			}
		}
		return DirExists(path);
	}

	void RemoveDirRecursive(const std::wstring& dir)
	{
		if (!DirExists(dir)) return;
		std::wstring pattern = LongPath(dir + L"\\*");
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
		if (h != INVALID_HANDLE_VALUE)
		{
			do
			{
				if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
				std::wstring child = dir + L"\\" + fd.cFileName;
				if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
					RemoveDirRecursive(child);
				else
				{
					SetFileAttributesW(LongPath(child).c_str(), FILE_ATTRIBUTE_NORMAL);
					DeleteFileW(LongPath(child).c_str());
				}
			} while (FindNextFileW(h, &fd));
			FindClose(h);
		}
		SetFileAttributesW(LongPath(dir).c_str(), FILE_ATTRIBUTE_DIRECTORY);
		RemoveDirectoryW(LongPath(dir).c_str());
	}

	std::wstring LocalAppDataDir()
	{
		wchar_t buf[MAX_PATH] = { 0 };
		if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA | CSIDL_FLAG_CREATE, nullptr, 0, buf)))
			return buf;
		return L".";
	}

	std::wstring CacheDir()
	{
		std::wstring d = LocalAppDataDir() + L"\\FuInstaller\\cache";
		EnsureDirRecursive(d);
		return d;
	}

	std::wstring FileVersionOf(const std::wstring& exePath)
	{
		DWORD dummy = 0;
		DWORD size = GetFileVersionInfoSizeW(LongPath(exePath).c_str(), &dummy);
		if (!size) return {};
		std::vector<BYTE> buf(size);
		if (!GetFileVersionInfoW(LongPath(exePath).c_str(), 0, size, buf.data())) return {};
		VS_FIXEDFILEINFO* fi = nullptr;
		UINT len = 0;
		if (VerQueryValueW(buf.data(), L"\\", (void**)&fi, &len) && fi)
			return util::Format(L"%u.%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS), HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
		return {};
	}

	std::vector<int> ParseVersion(const std::wstring& s)
	{
		std::vector<int> out;
		int cur = 0;
		bool has = false;
		for (wchar_t c : s)
		{
			if (c >= L'0' && c <= L'9') { cur = cur * 10 + (c - L'0'); has = true; }
			else if (c == L'.' || c == L'-') { if (has) out.push_back(cur); cur = 0; has = false; }
		}
		if (has) out.push_back(cur);
		return out;
	}

	bool VersionEqual(const std::wstring& a, const std::wstring& b)
	{
		auto va = ParseVersion(a), vb = ParseVersion(b);
		size_t n = std::max(va.size(), vb.size());
		for (size_t i = 0; i < n; ++i)
		{
			int x = i < va.size() ? va[i] : 0, y = i < vb.size() ? vb[i] : 0;
			if (x != y) return false;
		}
		return true;
	}

	bool CreateDesktopShortcut(const std::wstring& exePath, const std::wstring& workDir, const std::wstring& desc, std::wstring& err)
	{
		wchar_t desktop[MAX_PATH] = { 0 };
		if (FAILED(SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY | CSIDL_FLAG_CREATE, nullptr, 0, desktop)))
		{
			err = L"无法定位桌面目录";
			return false;
		}
		std::wstring lnk = std::wstring(desktop) + L"\\FuFumidi.lnk";
		IShellLinkW* link = nullptr;
		HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, (void**)&link);
		if (FAILED(hr) || !link)
		{
			err = util::Format(L"创建快捷方式失败（0x%08X）", (unsigned)hr);
			return false;
		}
		link->SetPath(exePath.c_str());
		link->SetWorkingDirectory(workDir.c_str());
		link->SetDescription(desc.c_str());
		link->SetIconLocation(exePath.c_str(), 0);
		IPersistFile* pf = nullptr;
		hr = link->QueryInterface(IID_IPersistFile, (void**)&pf);
		if (SUCCEEDED(hr) && pf)
		{
			hr = pf->Save(lnk.c_str(), TRUE);
			pf->Release();
		}
		link->Release();
		if (FAILED(hr))
		{
			err = util::Format(L"写入快捷方式失败（0x%08X）", (unsigned)hr);
			return false;
		}
		return true;
	}

	bool WriteTextFileUtf8(const std::wstring& path, const std::string& text)
	{
		HANDLE h = CreateFileW(LongPath(path).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (h == INVALID_HANDLE_VALUE) return false;
		DWORD wr = 0;
		bool ok = WriteFile(h, text.data(), (DWORD)text.size(), &wr, nullptr) && wr == text.size();
		CloseHandle(h);
		return ok;
	}

	bool ReadTextFileUtf8(const std::wstring& path, std::string& out)
	{
		HANDLE h = CreateFileW(LongPath(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (h == INVALID_HANDLE_VALUE) return false;
		LARGE_INTEGER li = {};
		if (!GetFileSizeEx(h, &li) || li.QuadPart > 8LL * 1024 * 1024) { CloseHandle(h); return false; }
		out.resize((size_t)li.QuadPart);
		DWORD got = 0;
		bool ok = out.empty() || (ReadFile(h, out.data(), (DWORD)out.size(), &got, nullptr) && got == out.size());
		CloseHandle(h);
		return ok;
	}

	bool EndsWith(const std::wstring& s, const std::wstring& suffix)
	{
		return util::EndsWithI(s, suffix);
	}
}

namespace
{
	std::wstring g_devLocalZip;
	bool g_devSkipVersion = false;
}

void SetDevLocalZip(const std::wstring& path) { g_devLocalZip = path; }
void SetDevSkipVersion(bool skip) { g_devSkipVersion = skip; }

std::wstring NormalizeInstallPath(const std::wstring& input)
{
	std::wstring s = util::Trim(input);
	while (!s.empty() && (s.back() == L'"' || s.back() == L' ')) s.pop_back();
	while (!s.empty() && s.front() == L'"') s.erase(s.begin());
	if (s.empty()) return {};
	// expand environment variables like %USERPROFILE%
	wchar_t expanded[1024] = { 0 };
	DWORD n = ExpandEnvironmentStringsW(s.c_str(), expanded, _countof(expanded));
	if (n > 0 && n < _countof(expanded)) s = expanded;
	std::wstring full(1024, L'\0');
	DWORD len = GetFullPathNameW(s.c_str(), (DWORD)full.size(), &full[0], nullptr);
	if (len == 0) return {};
	full.resize(len);
	while (full.size() > 3 && (full.back() == L'\\' || full.back() == L'/')) full.pop_back();
	for (auto& c : full) if (c == L'/') c = L'\\';
	return full;
}

std::wstring DefaultInstallDir()
{
	wchar_t exe[MAX_PATH * 4] = { 0 };
	DWORD n = GetModuleFileNameW(nullptr, exe, _countof(exe));
	if (!n) return L"D:\\FuFumidi";
	std::wstring p(exe, n);
	size_t pos = p.rfind(L'\\');
	std::wstring dir = pos == std::wstring::npos ? L"." : p.substr(0, pos);
	return dir + L"\\FuFumidi";
}

bool DirLooksOccupied(const std::wstring& dir)
{
	if (!DirExists(dir)) return false;
	bool empty = true;
	if (!IsDirEmpty(dir, empty)) return true;
	return !empty;
}

namespace
{
	bool ProcessRunningInDir(const std::wstring& dir, std::wstring& procName)
	{
		std::wstring prefix = dir;
		if (!prefix.empty() && prefix.back() != L'\\') prefix += L'\\';
		HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
		if (snap == INVALID_HANDLE_VALUE) return false;
		PROCESSENTRY32W pe = {};
		pe.dwSize = sizeof(pe);
		DWORD self = GetCurrentProcessId();
		bool found = false;
		if (Process32FirstW(snap, &pe))
		{
			do
			{
				if (pe.th32ProcessID == self || pe.th32ProcessID == 0) continue;
				HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
				if (!hp) continue;
				wchar_t path[MAX_PATH * 4] = { 0 };
				DWORD sz = _countof(path);
				bool hit = false;
				if (QueryFullProcessImageNameW(hp, 0, path, &sz) && sz > prefix.size())
				{
					if (_wcsnicmp(path, prefix.c_str(), prefix.size()) == 0)
					{
						hit = true;
						procName = pe.szExeFile;
					}
				}
				CloseHandle(hp);
				if (hit) { found = true; break; }
			} while (Process32NextW(snap, &pe));
		}
		CloseHandle(snap);
		return found;
	}

	// Runs "<this exe> --rm-dir <dir>" detached so big old trees are deleted after the UI is free.
	void SpawnRmDirAsync(const std::wstring& dir)
	{
		if (dir.empty()) return;
		wchar_t exe[MAX_PATH * 4] = { 0 };
		DWORD n = GetModuleFileNameW(nullptr, exe, _countof(exe));
		if (!n) return;
		std::wstring cmd = L"\"" + std::wstring(exe, n) + L"\" --rm-dir \"" + dir + L"\"";
		STARTUPINFOW si = {};
		si.cb = sizeof(si);
		si.dwFlags = STARTF_USESHOWWINDOW;
		si.wShowWindow = SW_HIDE;
		PROCESS_INFORMATION pi = {};
		if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
		{
			CloseHandle(pi.hThread);
			CloseHandle(pi.hProcess);
		}
	}

	void ListSiblingDirs(const std::wstring& dir, const std::wstring& suffixPrefix, std::vector<std::wstring>& out)
	{
		size_t slash = dir.rfind(L'\\');
		if (slash == std::wstring::npos) return;
		std::wstring parent = dir.substr(0, slash);
		std::wstring base = dir.substr(slash + 1);
		if (base.empty()) return;
		std::wstring pattern = parent + L"\\" + base + suffixPrefix + L"*";
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
		if (h == INVALID_HANDLE_VALUE) return;
		do
		{
			if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
			if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
			out.push_back(parent + L"\\" + fd.cFileName);
		} while (FindNextFileW(h, &fd));
		FindClose(h);
	}

	// Remove leftover "<dir>.fuinstaller_new_*" / ".fuinstaller_old_*" trees in the background.
	void SweepStaleUpgradeDirs(const std::wstring& dir)
	{
		std::vector<std::wstring> junk;
		ListSiblingDirs(dir, L".fuinstaller_new_", junk);
		ListSiblingDirs(dir, L".fuinstaller_old_", junk);
		for (auto& j : junk) SpawnRmDirAsync(j);
	}

	// If the previous upgrade died between the two directory renames, put the old tree back.
	bool RecoverInterruptedUpgrade(const std::wstring& dir)
	{
		if (FileExists(dir + L"\\FuFumidi.exe")) return false;
		std::vector<std::wstring> backups;
		ListSiblingDirs(dir, L".fuinstaller_old_", backups);
		std::wstring best;
		unsigned long long bestTime = 0;
		for (auto& b : backups)
		{
			if (!FileExists(b + L"\\FuFumidi.exe")) continue;
			WIN32_FILE_ATTRIBUTE_DATA fad = {};
			if (GetFileAttributesExW(b.c_str(), GetFileExInfoStandard, &fad))
			{
				unsigned long long t = ((unsigned long long)fad.ftLastWriteTime.dwHighDateTime << 32) | fad.ftLastWriteTime.dwLowDateTime;
				if (best.empty() || t > bestTime) { best = b; bestTime = t; }
			}
		}
		if (best.empty()) return false;
		if (DirExists(dir))
		{
			std::wstring junk = dir + L".fuinstaller_new_" + std::to_wstring((unsigned long)GetCurrentProcessId());
			if (MoveFileExW(LongPath(dir).c_str(), LongPath(junk).c_str(), 0))
				SpawnRmDirAsync(junk);
			else
				return false;
		}
		if (!MoveFileExW(LongPath(best).c_str(), LongPath(dir).c_str(), 0)) return false;
		for (auto& b : backups) if (b != best) SpawnRmDirAsync(b);
		return true;
	}
}

int CompareVersions(const std::wstring& a, const std::wstring& b)
{
	auto va = ParseVersion(a), vb = ParseVersion(b);
	size_t n = std::max(va.size(), vb.size());
	for (size_t i = 0; i < n; ++i)
	{
		int x = i < va.size() ? va[i] : 0, y = i < vb.size() ? vb[i] : 0;
		if (x != y) return x < y ? -1 : 1;
	}
	return 0;
}

void RemoveDirTree(const std::wstring& dir)
{
	RemoveDirRecursive(dir);
}

std::wstring InstalledVersionIn(const std::wstring& dir)
{
	if (dir.empty()) return {};
	std::wstring exe = dir + L"\\FuFumidi.exe";
	if (!FileExists(exe)) return {};
	std::wstring v = FileVersionOf(exe);
	auto parts = ParseVersion(v);
	if (parts.empty()) return {};
	while (parts.size() < 3) parts.push_back(0);
	// PE versions are major.minor.build.revision -> display major.minor.build (e.g. 7.0.0)
	std::wstring out;
	for (size_t i = 0; i < 3; ++i) { if (i) out += L"."; out += std::to_wstring(parts[i]); }
	return out;
}

bool LaunchInstalled(const std::wstring& dir, std::wstring& err)
{
	std::wstring exe = dir + L"\\FuFumidi.exe";
	if (!FileExists(exe)) { err = L"找不到 FuFumidi.exe"; return false; }
	HINSTANCE r = ShellExecuteW(nullptr, L"open", exe.c_str(), nullptr, dir.c_str(), SW_SHOWNORMAL);
	if ((INT_PTR)r <= 32) { err = util::Format(L"启动 FuFumidi 失败（%s）", util::Win32ErrorText((DWORD)(INT_PTR)r).c_str()); return false; }
	return true;
}

bool ResolveLatest(Source src, ReleaseInfo& out, std::wstring& err)
{
	out = ReleaseInfo();
	out.source = src;
	if (src == Source::GitHub)
	{
		HttpTextResult r = HttpGetText(kGithubApiLatest, L"application/vnd.github+json");
		if (r.ok)
		{
			JsonValue root;
			if (JsonParse(r.body, root) && root.type == JsonValue::Type::Obj)
			{
				out.tag = util::Utf8ToWide(root.getStr("tag_name"));
				out.version = out.tag.empty() ? L"" : (out.tag[0] == L'v' || out.tag[0] == L'V' ? out.tag.substr(1) : out.tag);
				out.published = util::Utf8ToWide(root.getStr("published_at")).substr(0, 10);
				const JsonValue* assets = root.find("assets");
				if (assets && assets->type == JsonValue::Type::Arr)
				{
					for (const auto& a : assets->arr)
					{
						std::wstring name = util::Utf8ToWide(a.getStr("name"));
						if (EndsWith(name, kUnpackedSuffix))
						{
							out.assetName = name;
							out.assetUrl = util::Utf8ToWide(a.getStr("browser_download_url"));
							out.assetSize = (unsigned long long)a.getNum("size", 0);
							break;
						}
					}
				}
				if (out.assetName.empty())
				{
					err = util::Format(L"GitHub v%s 没有发布便携包（*%s）", out.version.c_str(), kUnpackedSuffix);
					return false;
				}
				if (out.assetUrl.empty())
					out.assetUrl = util::Format(L"%s/download/%s/%s", kGithubReleases, out.tag.c_str(), out.assetName.c_str());
				out.valid = true;
				return true;
			}
			err = L"GitHub 返回了无法解析的版本信息";
			return false;
		}
		// API unavailable (rate limit etc.): fall back to the releases/latest redirect page
		HttpTextResult page = HttpGetText(std::wstring(kGithubReleases) + L"/latest", L"text/html");
		std::wstring tag;
		if (page.ok)
		{
			size_t pos = page.body.find("/releases/tag/");
			if (pos != std::string::npos)
			{
				size_t a = pos + 14;
				size_t b = a;
				while (b < page.body.size() && (isalnum((unsigned char)page.body[b]) || page.body[b] == '.' || page.body[b] == '-' || page.body[b] == '_')) ++b;
				tag = util::Utf8ToWide(page.body.substr(a, b - a));
			}
		}
		if (tag.empty())
		{
			err = util::Format(L"无法获取 GitHub 最新版本：%s", r.error.empty() ? L"网络不可用" : r.error.c_str());
			return false;
		}
		out.tag = tag;
		out.version = (!tag.empty() && (tag[0] == L'v' || tag[0] == L'V')) ? tag.substr(1) : tag;
		out.assetName = util::Format(L"FuFumidi-%s%s", out.version.c_str(), kUnpackedSuffix);
		out.assetUrl = util::Format(L"%s/download/%s/%s", kGithubReleases, out.tag.c_str(), out.assetName.c_str());
		out.valid = true;
		return true;
	}
	else
	{
		HttpTextResult r = HttpGetText(kCnbReleases, L"application/vnd.cnb.api+json");
		if (!r.ok)
		{
			err = util::Format(L"无法获取 CNB 最新版本：%s", r.error.empty() ? L"网络不可用" : r.error.c_str());
			return false;
		}
		JsonValue root;
		if (!JsonParse(r.body, root) || root.type != JsonValue::Type::Arr)
		{
			err = L"CNB 返回了无法解析的版本信息";
			return false;
		}
		const JsonValue* best = nullptr;
		std::vector<int> bestVer;
		for (const auto& rel : root.arr)
		{
			if (rel.type != JsonValue::Type::Obj) continue;
			if (rel.getBool("draft", false) || rel.getBool("prerelease", false)) continue;
			std::wstring tag = util::Utf8ToWide(rel.getStr("tag_name"));
			if (tag.empty()) continue;
			// prefer the release marked latest; otherwise highest numeric version
			if (rel.getBool("is_latest", false))
			{
				best = &rel;
				break;
			}
			auto v = ParseVersion(tag);
			if (!best || v > bestVer) { best = &rel; bestVer = v; }
		}
		if (!best)
		{
			err = L"CNB 上没有可用的 FuFumidi Release";
			return false;
		}
		out.tag = util::Utf8ToWide(best->getStr("tag_name"));
		out.version = (!out.tag.empty() && (out.tag[0] == L'v' || out.tag[0] == L'V')) ? out.tag.substr(1) : out.tag;
		out.published = util::Utf8ToWide(best->getStr("published_at")).substr(0, 10);
		const JsonValue* assets = best->find("assets");
		if (assets && assets->type == JsonValue::Type::Arr)
		{
			for (const auto& a : assets->arr)
			{
				std::wstring name = util::Utf8ToWide(a.getStr("name"));
				if (EndsWith(name, kUnpackedSuffix))
				{
					out.assetName = name;
					out.assetUrl = util::Utf8ToWide(a.getStr("browser_download_url"));
					out.assetSize = (unsigned long long)a.getNum("size", 0);
					break;
				}
			}
		}
		if (out.assetName.empty())
		{
			// CNB mirror currently only carries installers, not the portable zip.
			// Fall back to the GitHub asset for the same version so the CNB option still works.
			std::wstring cnbVer = out.version;
			ReleaseInfo gh;
			std::wstring ghErr;
			if (ResolveLatest(Source::GitHub, gh, ghErr))
			{
				std::wstring cnbNote = util::Format(L"CNB 尚未上传 v%s 的便携包，已自动改用 GitHub 下载", cnbVer.c_str());
				out = gh;
				out.note = cnbNote;
				return true;
			}
			err = util::Format(L"CNB 镜像尚未上传 v%s 的便携包（*%s），且 GitHub 也获取失败：%s", out.version.c_str(), kUnpackedSuffix, ghErr.c_str());
			return false;
		}
		if (out.assetUrl.empty())
			out.assetUrl = std::wstring(kCnbDownloadBase) + out.tag + L"/" + out.assetName;
		out.valid = true;
		return true;
	}
}

// ---------------------------------------------------------------- python dependency step
namespace
{
	bool RunProcessCapture(const std::wstring& exe, const std::wstring& args, const std::wstring& workDir,
		std::string& out, DWORD& exitCode, std::wstring& err,
		const std::function<void(double)>& onTick, const std::function<bool()>& isCanceled, unsigned long long timeoutMs)
	{
		exitCode = 0;
		SECURITY_ATTRIBUTES sa = {};
		sa.nLength = sizeof(sa);
		sa.bInheritHandle = TRUE;
		HANDLE rd = nullptr, wr = nullptr;
		if (!CreatePipe(&rd, &wr, &sa, 0))
		{
			err = util::Win32ErrorText(GetLastError());
			return false;
		}
		SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
		HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
		STARTUPINFOW si = {};
		si.cb = sizeof(si);
		si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
		si.wShowWindow = SW_HIDE;
		si.hStdInput = nul;
		si.hStdOutput = wr;
		si.hStdError = wr;
		std::wstring cmd = L"\"" + exe + L"\" " + args;
		PROCESS_INFORMATION pi = {};
		auto t0 = std::chrono::steady_clock::now();
		BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
			workDir.empty() ? nullptr : workDir.c_str(), &si, &pi);
		DWORD spawnErr = GetLastError();
		CloseHandle(wr);
		if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
		if (!ok)
		{
			CloseHandle(rd);
			err = util::Win32ErrorText(spawnErr);
			return false;
		}
		auto drain = [&]()
		{
			for (;;)
			{
				DWORD avail = 0;
				if (!PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) || avail == 0) break;
				char buf[8192];
				DWORD want = avail > (DWORD)sizeof(buf) ? (DWORD)sizeof(buf) : avail;
				DWORD got = 0;
				if (!ReadFile(rd, buf, want, &got, nullptr) || got == 0) break;
				if (out.size() < 512 * 1024) out.append(buf, got);
			}
		};
		bool killed = false;
		for (;;)
		{
			drain();
			if (WaitForSingleObject(pi.hProcess, WAIT_TIMEOUT) == WAIT_OBJECT_0) break;
			double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
			if (isCanceled && isCanceled())
			{
				TerminateProcess(pi.hProcess, 1);
				killed = true;
				err = L"已取消";
				break;
			}
			if (secs * 1000.0 > (double)timeoutMs)
			{
				TerminateProcess(pi.hProcess, 1);
				killed = true;
				err = L"依赖安装超时";
				break;
			}
			if (onTick) onTick(secs);
			Sleep(60);
		}
		if (!killed) WaitForSingleObject(pi.hProcess, 5000);
		drain();
		GetExitCodeProcess(pi.hProcess, &exitCode);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		CloseHandle(rd);
		return !killed;
	}

	struct DepsOutcome
	{
		bool ok = true;
		bool skipped = false;
		std::wstring detail;
		std::wstring error;
	};

	// Runs the installed app's own engine/deps.py ("install --group all") with the bundled Python.
	// When the portable zip already ships the full site-packages this only verifies every group
	// (~20 s, no network needed); if anything is missing or broken it pip-installs it from the
	// mirror chain baked into deps.py.
	DepsOutcome EnsurePythonDeps(const std::wstring& dir, DepsSource depsSource,
		const std::function<void(const std::wstring&)>& status,
		const std::function<void(int)>& progress,
		const std::function<bool()>& canceled)
	{
		DepsOutcome r;
		const std::wstring py = dir + L"\\resources\\python\\python.exe";
		const std::wstring engineDir = dir + L"\\resources\\app.asar.unpacked\\engine";
		const std::wstring depsPy = engineDir + L"\\deps.py";
		if (!FileExists(py) || !FileExists(depsPy))
		{
			r.skipped = true;
			r.detail = L"未找到 Python 运行时或依赖脚本，已跳过依赖检查";
			return r;
		}
		const bool global = depsSource == DepsSource::Global;
		const wchar_t* srcLabel = global ? L"官方 PyPI（国外）" : L"国内镜像（清华 / 阿里）";
		status(util::Format(L"检查 Python 依赖（%s）…", srcLabel));
		progress(880);
		// Never let a stale global PYTHONPATH/PYTHONHOME hijack the bundled runtime.
		SetEnvironmentVariableW(L"PYTHONHOME", nullptr);
		SetEnvironmentVariableW(L"PYTHONPATH", nullptr);
		SetEnvironmentVariableW(L"PYTHONSTARTUP", nullptr);
		SetEnvironmentVariableW(L"PYTHONUTF8", L"1");
		SetEnvironmentVariableW(L"PYTHONIOENCODING", L"utf-8");
		SetEnvironmentVariableW(L"FUFUMIDI_DEP_SOURCE", global ? L"global" : L"cn");

		// The shipped deps.py hard-codes its mirror tables (domestic mirrors first). To honour the
		// user's 国内/国外 choice without touching the installed app files, run a temp copy of the
		// script with the tables overridden right before __main__.
		std::wstring scriptPath = depsPy;
		std::wstring tmpScript;
		{
			std::string src;
			if (ReadTextFileUtf8(depsPy, src))
			{
				size_t anchor = src.rfind("if __name__");
				if (anchor != std::string::npos)
				{
					std::string over = "\n# ---- FuInstaller: dependency source override ----\n";
					if (global)
					{
						over += "MIRRORS = [\"https://pypi.org/simple\", None]\n";
						over += "GIT_MIRROR_PREFIXES = [\"https://github.com/\"]\n";
						over += "RAW_MIRROR_PREFIXES = [\"https://raw.githubusercontent.com/\"]\n";
					}
					else
					{
						over += "MIRRORS = [\"https://pypi.tuna.tsinghua.edu.cn/simple\", \"https://mirrors.aliyun.com/pypi/simple\", \"https://pypi.org/simple\", None]\n";
						over += "GIT_MIRROR_PREFIXES = [\"https://gh.jasonzeng.dev/https://github.com/\", \"https://ghfast.top/https://github.com/\", \"https://gh-proxy.com/https://github.com/\", \"https://github.com/\"]\n";
						over += "RAW_MIRROR_PREFIXES = [\"https://gh.jasonzeng.dev/https://raw.githubusercontent.com/\", \"https://ghfast.top/https://raw.githubusercontent.com/\", \"https://gh-proxy.com/https://raw.githubusercontent.com/\", \"https://raw.githubusercontent.com/\"]\n";
					}
					std::string patched = src.substr(0, anchor) + over + src.substr(anchor);
					wchar_t tmpDir[MAX_PATH] = { 0 };
					GetTempPathW(_countof(tmpDir), tmpDir);
					std::wstring d = std::wstring(tmpDir) + L"FuInstaller";
					CreateDirectoryW(d.c_str(), nullptr);
					tmpScript = d + L"\\deps_fi_" + std::to_wstring((unsigned long)GetCurrentProcessId()) + L".py";
					if (WriteTextFileUtf8(tmpScript, patched)) scriptPath = tmpScript;
					else tmpScript.clear();
				}
			}
		}

		std::string out;
		DWORD code = 0;
		std::wstring perr;
		auto tick = [&](double secs)
		{
			int creep = 880 + std::min(50, (int)(secs * 0.8));
			progress(creep);
			if (secs >= 3.0)
				status(util::Format(L"正在检查并补装 Python 依赖（%s）… 已用时 %d 秒", srcLabel, (int)secs));
		};
		bool started = RunProcessCapture(py, L"\"" + scriptPath + L"\" install --group all", engineDir, out, code, perr, tick, canceled, 45ULL * 60 * 1000);
		if (!tmpScript.empty()) DeleteFileW(LongPath(tmpScript).c_str());
		if (!started)
		{
			r.ok = false;
			r.error = (perr == L"已取消") ? L"已取消" : (L"无法执行 Python 依赖检查：" + perr);
			return r;
		}

		bool sawResult = false, anyFail = false;
		std::wstring lastErr, lastLine;
		std::vector<std::wstring> installed;
		size_t pos = 0;
		const std::string tag = "###RESULT ";
		while (pos < out.size())
		{
			size_t nl = out.find('\n', pos);
			std::string line = out.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
			pos = (nl == std::string::npos) ? out.size() : nl + 1;
			while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
			if (line.empty()) continue;
			lastLine = util::Utf8ToWide(line);
			if (line.compare(0, tag.size(), tag) != 0) continue;
			JsonValue v;
			if (!JsonParse(line.substr(tag.size()), v) || v.type != JsonValue::Type::Obj) continue;
			sawResult = true;
			if (!v.getBool("ok", false))
			{
				anyFail = true;
				std::wstring e = util::Utf8ToWide(v.getStr("error"));
				if (!e.empty()) lastErr = e;
				continue;
			}
			for (const char* key : { "installed", "repaired" })
			{
				const JsonValue* arr = v.find(key);
				if (arr && arr->type == JsonValue::Type::Arr)
				{
					for (const auto& it : arr->arr)
					{
						if (it.type == JsonValue::Type::Str)
						{
							std::wstring n = util::Utf8ToWide(it.str);
							if (!n.empty()) installed.push_back(n);
						}
					}
				}
			}
		}
		if (code != 0 || anyFail || !sawResult)
		{
			r.ok = false;
			std::wstring msg = lastErr;
			if (msg.empty()) msg = lastLine.empty() ? util::Format(L"退出码 %lu", (unsigned long)code) : lastLine;
			r.error = L"Python 依赖安装失败：" + msg;
			return r;
		}
		r.ok = true;
		if (!installed.empty())
		{
			std::wstring list;
			for (size_t i = 0; i < installed.size() && i < 5; ++i)
			{
				if (i) list += L"、";
				list += installed[i];
			}
			if (installed.size() > 5) list += util::Format(L" 等 %d 项", (int)installed.size());
			r.detail = L"已补装 Python 依赖：" + list;
		}
		else
		{
			r.detail = L"Python 依赖已齐备（转录 / 钢琴 / 分离 / 歌声合成）";
		}
		return r;
	}
}

InstallOutcome RunInstall(const ReleaseInfo& rel, const std::wstring& targetDir, DepsSource depsSource, const InstallCallbacks& cb)
{
	InstallOutcome out;
	auto stageTitle = [&](const std::wstring& s) { if (cb.onStage) cb.onStage(s); };
	auto status = [&](const std::wstring& s) { if (cb.onStatus) cb.onStatus(s); };
	auto progress = [&](int p) { if (cb.onProgress) cb.onProgress(std::min(1000, std::max(0, p))); };
	auto canceled = [&]() -> bool { return cb.isCanceled && cb.isCanceled(); };

	if (!rel.valid) { out.error = L"尚未获取到最新版本信息"; return out; }
	std::wstring dir = NormalizeInstallPath(targetDir);
	if (dir.empty()) { out.error = L"请填写安装目录"; return out; }
	if (dir.size() <= 3) { out.error = L"不能直接安装到磁盘根目录，请新建一个独立目录"; return out; }

	// If a previous upgrade was interrupted right between the two renames, put the old tree back.
	RecoverInterruptedUpgrade(dir);

	bool dirExists = DirExists(dir);
	bool existingInstall = FileExists(dir + L"\\FuFumidi.exe");
	std::wstring existingVersion;
	if (existingInstall)
	{
		existingVersion = InstalledVersionIn(dir);
		std::wstring running;
		if (ProcessRunningInDir(dir, running))
		{
			out.error = util::Format(L"检测到 FuFumidi 正在运行（%s），请先完全退出后再更新", running.c_str());
			return out;
		}
		SweepStaleUpgradeDirs(dir);
	}
	if (dirExists)
	{
		if (!existingInstall && DirLooksOccupied(dir))
		{
			out.error = L"目标目录已存在且不是 FuFumidi 安装目录，请选择一个新目录";
			return out;
		}
	}
	else if (FileExists(dir))
	{
		out.error = L"目标路径已被一个同名文件占用";
		return out;
	}

	bool createdNew = false;
	if (!dirExists)
	{
		if (!EnsureDirRecursive(dir))
		{
			out.error = util::Format(L"无法创建安装目录：%s", util::Win32ErrorText(GetLastError()).c_str());
			return out;
		}
		createdNew = true;
	}
	const DWORD selfPid = GetCurrentProcessId();
	// Upgrades extract into a sibling staging tree first; the old install stays untouched until
	// the new tree is fully extracted and verified.
	std::wstring stagingDir;
	std::wstring extractDir = dir;
	if (existingInstall)
	{
		stagingDir = dir + L".fuinstaller_new_" + std::to_wstring((unsigned long)selfPid);
		extractDir = stagingDir;
		if (!EnsureDirRecursive(stagingDir))
		{
			out.error = util::Format(L"无法创建更新临时目录：%s", util::Win32ErrorText(GetLastError()).c_str());
			return out;
		}
	}
	auto fail = [&](const std::wstring& e) -> InstallOutcome
	{
		if (!stagingDir.empty()) RemoveDirRecursive(stagingDir);
		if (createdNew) RemoveDirRecursive(dir);
		out.ok = false;
		out.error = e;
		return out;
	};

	// ---- 1) download (resumable) ----
	std::wstring cache = CacheDir();
	std::wstring zipPath = cache + L"\\" + rel.assetName;
	std::wstring partPath = zipPath + L".part";
	bool zipReady = false;
	bool usedLocalZip = false;
	wchar_t envZip[1024] = { 0 };
	if (!g_devLocalZip.empty() && FileExists(g_devLocalZip))
	{
		// dev/test hook: use a local package instead of downloading (never deleted afterwards)
		zipPath = g_devLocalZip;
		zipReady = true;
		usedLocalZip = true;
	}
	else if (GetEnvironmentVariableW(L"FUINSTALLER_LOCAL_ZIP", envZip, _countof(envZip)) > 0 && FileExists(envZip))
	{
		// dev/test hook: use a local package instead of downloading (never deleted afterwards)
		zipPath = envZip;
		zipReady = true;
		usedLocalZip = true;
	}
	if (!zipReady && FileExists(zipPath))
	{
		WIN32_FILE_ATTRIBUTE_DATA fad = {};
		if (GetFileAttributesExW(LongPath(zipPath).c_str(), GetFileExInfoStandard, &fad))
		{
			unsigned long long sz = ((unsigned long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
			if (rel.assetSize == 0 || sz == rel.assetSize) zipReady = true;
			else DeleteFileW(LongPath(zipPath).c_str());
		}
	}
	if (!zipReady)
	{
		stageTitle(L"正在下载");
		status(util::Format(L"连接下载服务器：%s", rel.source == Source::CNB ? L"CNB（国内镜像）" : L"GitHub"));
		progress(0);
		auto t0 = std::chrono::steady_clock::now();
		auto lastT = t0;
		unsigned long long lastB = 0;
		bool firstCb = true;
		std::mutex noticeMtx;
		std::wstring noticeText;
		std::chrono::steady_clock::time_point noticeUntil{};
		HttpNoticeFn nf = [&](const std::wstring& msg)
		{
			std::lock_guard<std::mutex> lk(noticeMtx);
			noticeText = msg;
			noticeUntil = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			status(msg);
		};
		HttpProgressFn pf = [&](unsigned long long got, unsigned long long total)
		{
			auto now = std::chrono::steady_clock::now();
			bool final = (total && got >= total);
			if (firstCb)
			{
				// resumed downloads start above zero: use the first sample as the speed baseline
				firstCb = false;
				lastT = now;
				lastB = got;
				if (!final) return;
			}
			double dt = std::chrono::duration<double>(now - lastT).count();
			if (dt < 0.25 && !final) return;
			double speed = dt > 0.001 ? (double)(got - lastB) / dt : 0.0;
			lastT = now;
			lastB = got;
			int pct = total ? (int)(got * 100ULL / total) : 0;
			int permille = total ? (int)(600ULL * got / total) : 0;
			std::wstring etaText = L"…";
			if (speed > 1024 && total > got) etaText = util::DurationText((unsigned long long)((double)(total - got) / speed));
			std::wstring notice;
			{
				std::lock_guard<std::mutex> lk(noticeMtx);
				if (std::chrono::steady_clock::now() < noticeUntil) notice = noticeText;
			}
			if (!notice.empty())
				status(util::Format(L"%s · v%s · %d%%", notice.c_str(), rel.version.c_str(), pct));
			else
				status(util::Format(L"v%s · %d%% · %s/s · 剩余 %s", rel.version.c_str(), pct,
					util::SizeText((unsigned long long)speed).c_str(), etaText.c_str()));
			progress(permille);
		};
		HttpDownloadResult dr = HttpDownloadFile(rel.assetUrl, partPath, pf, cb.isCanceled, nf);
		if (!dr.ok)
		{
			if (dr.canceled) { out.canceled = true; if (createdNew) RemoveDirRecursive(dir); out.error = L"已取消"; return out; }
			return fail(L"下载失败：" + (dr.error.empty() ? std::wstring(L"未知网络错误") : dr.error));
		}
		DeleteFileW(LongPath(zipPath).c_str());
		if (!MoveFileExW(LongPath(partPath).c_str(), LongPath(zipPath).c_str(), MOVEFILE_REPLACE_EXISTING))
		{
			// fall back: keep using part file as zip
			zipPath = partPath;
		}
		progress(600);
	}

	// ---- 2) extract ----
	stageTitle(L"正在解压");
	status(util::Format(L"解压到 %s", dir.c_str()));
	progress(600);
	ExtractCallbacks ec;
	ec.onProgress = [&](int done, int total)
	{
		if (total <= 0) return;
		status(util::Format(L"已解出 %d / %d 个文件", done, total));
		progress(600 + (int)(240.0 * done / total));
	};
	ec.isCanceled = cb.isCanceled;
	std::wstring xerr;
	if (!ExtractZipToDir(zipPath, extractDir, ec, xerr))
	{
		if (xerr == L"已取消") { out.canceled = true; if (createdNew) RemoveDirRecursive(dir); out.error = L"已取消"; return out; }
		return fail(util::Format(L"解压失败：%s", xerr.c_str()));
	}
	progress(840);

	// ---- 3) verify ----
	stageTitle(L"正在校验");
	status(L"校验 FuFumidi.exe 与 resources\\app.asar");
	{
		std::wstring exe = extractDir + L"\\FuFumidi.exe";
		std::wstring asar = extractDir + L"\\resources\\app.asar";
		if (!FileExists(exe)) return fail(L"安装校验失败：缺少 FuFumidi.exe");
		if (!FileExists(asar)) return fail(L"安装校验失败：缺少 resources\\app.asar");
		std::wstring fv = FileVersionOf(exe);
		wchar_t skipVer[16] = { 0 };
		bool devSkip = g_devSkipVersion || (GetEnvironmentVariableW(L"FUINSTALLER_SKIP_VERSION_CHECK", skipVer, _countof(skipVer)) > 0 && skipVer[0] == L'1');
		if (!devSkip && !fv.empty() && !VersionEqual(fv, rel.version))
			return fail(util::Format(L"版本校验失败：FuFumidi.exe 版本为 %s，与目标版本 %s 不一致", fv.c_str(), rel.version.c_str()));
	}
	progress(870);

	// ---- 3c) upgrade swap: old dir -> backup, staging -> dir, FuFumidiData -> new dir ----
	bool swapped = false;
	bool dataMoved = false;
	std::wstring backupDir;
	if (existingInstall)
	{
		stageTitle(L"正在更新");
		status(existingVersion.empty() ? L"替换程序文件（保留 FuFumidiData）…"
			: util::Format(L"替换程序文件：v%s → v%s（保留 FuFumidiData）…", existingVersion.c_str(), rel.version.c_str()));
		backupDir = dir + L".fuinstaller_old_" + std::to_wstring((unsigned long)selfPid);
		if (!MoveFileExW(LongPath(dir).c_str(), LongPath(backupDir).c_str(), 0))
		{
			DWORD e = GetLastError();
			return fail(util::Format(L"无法替换旧版本目录（可能被杀毒软件/资源管理器占用）：%s", util::Win32ErrorText(e).c_str()));
		}
		if (!MoveFileExW(LongPath(extractDir).c_str(), LongPath(dir).c_str(), 0))
		{
			DWORD e = GetLastError();
			MoveFileExW(LongPath(backupDir).c_str(), LongPath(dir).c_str(), 0);
			out.ok = false;
			out.error = util::Format(L"无法启用新版本目录：%s", util::Win32ErrorText(e).c_str());
			RemoveDirRecursive(stagingDir);
			return out;
		}
		swapped = true;
		std::wstring dataSrc = backupDir + L"\\FuFumidiData";
		if (DirExists(dataSrc))
		{
			std::wstring dataDst = dir + L"\\FuFumidiData";
			if (DirExists(dataDst)) RemoveDirRecursive(dataDst);
			if (MoveFileExW(LongPath(dataSrc).c_str(), LongPath(dataDst).c_str(), 0))
			{
				dataMoved = true;
			}
			else
			{
				DWORD e = GetLastError();
				std::wstring junk = dir + L".fuinstaller_new_" + std::to_wstring((unsigned long)selfPid) + L"_rb";
				if (MoveFileExW(LongPath(dir).c_str(), LongPath(junk).c_str(), 0) &&
					MoveFileExW(LongPath(backupDir).c_str(), LongPath(dir).c_str(), 0))
					SpawnRmDirAsync(junk);
				out.ok = false;
				out.error = util::Format(L"迁移 FuFumidiData 失败（已回滚到旧版本）：%s", util::Win32ErrorText(e).c_str());
				return out;
			}
		}
	}
	auto rollbackSwap = [&]() -> bool
	{
		if (!swapped) return true;
		if (dataMoved)
		{
			std::wstring dataNow = dir + L"\\FuFumidiData";
			std::wstring dataBack = backupDir + L"\\FuFumidiData";
			if (DirExists(dataNow))
			{
				if (DirExists(dataBack)) RemoveDirRecursive(dataBack);
				if (!MoveFileExW(LongPath(dataNow).c_str(), LongPath(dataBack).c_str(), 0))
					return false;
			}
			dataMoved = false;
		}
		std::wstring junk = dir + L".fuinstaller_new_" + std::to_wstring((unsigned long)selfPid) + L"_rb";
		if (!MoveFileExW(LongPath(dir).c_str(), LongPath(junk).c_str(), 0)) return false;
		if (!MoveFileExW(LongPath(backupDir).c_str(), LongPath(dir).c_str(), 0))
		{
			MoveFileExW(LongPath(junk).c_str(), LongPath(dir).c_str(), 0);
			return false;
		}
		SpawnRmDirAsync(junk);
		swapped = false;
		return true;
	};

	// ---- 3b) python dependencies ----
	bool depsSkipped = false;
	{
		stageTitle(L"正在配置 Python 依赖");
		DepsOutcome dr = EnsurePythonDeps(dir, depsSource, status, progress, canceled);
		if (!dr.ok)
		{
			if (dr.error == L"已取消")
			{
				rollbackSwap();
				if (!stagingDir.empty()) RemoveDirRecursive(stagingDir);
				if (createdNew) RemoveDirRecursive(dir);
				out.canceled = true;
				out.error = L"已取消";
				return out;
			}
			std::wstring err = dr.error;
			if (swapped)
			{
				if (rollbackSwap()) err += L"（已回滚到旧版本）";
				else err += util::Format(L"（回滚失败，旧版本保留在 %s）", backupDir.c_str());
			}
			else if (!stagingDir.empty()) RemoveDirRecursive(stagingDir);
			else if (createdNew) RemoveDirRecursive(dir);
			out.ok = false;
			out.error = err;
			return out;
		}
		depsSkipped = dr.skipped;
		if (!dr.detail.empty()) status(dr.detail);
	}
	progress(950);

	// ---- 4) metadata + desktop shortcut ----
	std::wstring detailWarning;
	stageTitle(L"正在收尾");
	status(L"写入版本记录与桌面快捷方式");
	{
		std::string meta = "{";
		meta += "\"product\":\"FuFumidi\",";
		meta += "\"version\":\"" + util::WideToUtf8(rel.version) + "\",";
		meta += "\"tag\":\"" + util::WideToUtf8(rel.tag) + "\",";
		meta += "\"source\":\"" + std::string(rel.source == Source::CNB ? "cnb" : "github") + "\",";
		meta += "\"asset\":\"" + util::WideToUtf8(rel.assetName) + "\",";
		meta += "\"size\":" + std::to_string(rel.assetSize) + ",";
		meta += "\"installedAt\":\"" + util::WideToUtf8(util::TimeStampIsoUtc()) + "\",";
		if (swapped)
			meta += "\"previousVersion\":\"" + util::WideToUtf8(existingVersion) + "\",";
		meta += "\"installer\":\"FuInstaller 1.0.2\",";
		meta += "\"pythonDeps\":\"" + std::string(depsSkipped ? "skipped" : "ok") + "\",";
		meta += "\"depsSource\":\"" + std::string(depsSource == DepsSource::Global ? "global" : "cn") + "\"";
		meta += "}\n";
		WriteTextFileUtf8(dir + L"\\FuInstaller.json", meta);

		// also drop a small readme marker so users know the folder is portable
		std::wstring scErr;
		if (!CreateDesktopShortcut(dir + L"\\FuFumidi.exe", dir, L"FuFumidi 便携版", scErr))
		{
			// non-fatal: installation itself succeeded
			detailWarning = L"提示：桌面快捷方式创建失败（" + scErr + L"）";
		}
		if (!usedLocalZip)
		{
			DeleteFileW(LongPath(zipPath).c_str());
			DeleteFileW(LongPath(partPath).c_str());
			DeleteFileW(LongPath(partPath + L".state").c_str());
		}
		if (swapped) SpawnRmDirAsync(backupDir);
	}
	if (!detailWarning.empty()) status(detailWarning);
	progress(1000);
	out.ok = true;
	out.installDir = dir;
	out.upgraded = swapped;
	if (swapped) out.previousVersion = existingVersion;
	return out;
}
