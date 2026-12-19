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
#include <chrono>
#include <vector>
#include <algorithm>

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

std::wstring InstalledVersionIn(const std::wstring& dir)
{
	if (dir.empty()) return {};
	std::wstring exe = dir + L"\\FuFumidi.exe";
	if (!FileExists(exe)) return {};
	std::wstring v = FileVersionOf(exe);
	auto parts = ParseVersion(v);
	while (!parts.empty() && parts.back() == 0) parts.pop_back();
	if (parts.empty()) return {};
	std::wstring out;
	for (size_t i = 0; i < parts.size(); ++i) { if (i) out += L"."; out += std::to_wstring(parts[i]); }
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

InstallOutcome RunInstall(const ReleaseInfo& rel, const std::wstring& targetDir, const InstallCallbacks& cb)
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

	bool dirExists = DirExists(dir);
	if (dirExists)
	{
		if (!FileExists(dir + L"\\FuFumidi.exe") && DirLooksOccupied(dir))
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
	auto fail = [&](const std::wstring& e) -> InstallOutcome
	{
		if (createdNew) RemoveDirRecursive(dir);
		out.ok = false;
		out.error = e;
		return out;
	};

	// ---- 1) download (resumable) ----
	std::wstring cache = CacheDir();
	std::wstring zipPath = cache + L"\\" + rel.assetName;
	std::wstring partPath = zipPath + L".part";
	unsigned long long haveSize = 0;
	{
		WIN32_FILE_ATTRIBUTE_DATA fad = {};
		if (GetFileAttributesExW(LongPath(partPath).c_str(), GetFileExInfoStandard, &fad))
			haveSize = ((unsigned long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
	}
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
		unsigned long long lastB = haveSize;
		HttpProgressFn pf = [&](unsigned long long got, unsigned long long total)
		{
			auto now = std::chrono::steady_clock::now();
			double dt = std::chrono::duration<double>(now - lastT).count();
			bool final = (total && got >= total);
			if (dt < 0.25 && !final) return;
			double speed = dt > 0.001 ? (double)(got - lastB) / dt : 0.0;
			lastT = now;
			lastB = got;
			int pct = total ? (int)(got * 100ULL / total) : 0;
			int permille = total ? (int)(700ULL * got / total) : 0;
			std::wstring etaText = L"…";
			if (speed > 1024 && total > got) etaText = util::DurationText((unsigned long long)((double)(total - got) / speed));
			status(util::Format(L"v%s · %d%% · %s/s · 剩余 %s", rel.version.c_str(), pct,
				util::SizeText((unsigned long long)speed).c_str(), etaText.c_str()));
			progress(permille);
		};
		HttpDownloadResult dr = HttpDownloadFile(rel.assetUrl, partPath, pf, cb.isCanceled);
		if (!dr.ok)
		{
			if (dr.canceled) { out.canceled = true; if (createdNew) RemoveDirRecursive(dir); out.error = L"已取消"; return out; }
			return fail(util::Format(L"下载失败：%s", dr.error.c_str()));
		}
		DeleteFileW(LongPath(zipPath).c_str());
		if (!MoveFileExW(LongPath(partPath).c_str(), LongPath(zipPath).c_str(), MOVEFILE_REPLACE_EXISTING))
		{
			// fall back: keep using part file as zip
			zipPath = partPath;
		}
		progress(700);
	}

	// ---- 2) extract ----
	stageTitle(L"正在解压");
	status(util::Format(L"解压到 %s", dir.c_str()));
	progress(700);
	ExtractCallbacks ec;
	ec.onProgress = [&](int done, int total)
	{
		if (total <= 0) return;
		status(util::Format(L"已解出 %d / %d 个文件", done, total));
		progress(700 + (int)(260.0 * done / total));
	};
	ec.isCanceled = cb.isCanceled;
	std::wstring xerr;
	if (!ExtractZipToDir(zipPath, dir, ec, xerr))
	{
		if (xerr == L"已取消") { out.canceled = true; if (createdNew) RemoveDirRecursive(dir); out.error = L"已取消"; return out; }
		return fail(util::Format(L"解压失败：%s", xerr.c_str()));
	}
	progress(960);

	// ---- 3) verify ----
	stageTitle(L"正在校验");
	status(L"校验 FuFumidi.exe 与 resources\\app.asar");
	{
		std::wstring exe = dir + L"\\FuFumidi.exe";
		std::wstring asar = dir + L"\\resources\\app.asar";
		if (!FileExists(exe)) return fail(L"安装校验失败：缺少 FuFumidi.exe");
		if (!FileExists(asar)) return fail(L"安装校验失败：缺少 resources\\app.asar");
		std::wstring fv = FileVersionOf(exe);
		wchar_t skipVer[16] = { 0 };
		bool devSkip = g_devSkipVersion || (GetEnvironmentVariableW(L"FUINSTALLER_SKIP_VERSION_CHECK", skipVer, _countof(skipVer)) > 0 && skipVer[0] == L'1');
		if (!devSkip && !fv.empty() && !VersionEqual(fv, rel.version))
			return fail(util::Format(L"版本校验失败：FuFumidi.exe 版本为 %s，与目标版本 %s 不一致", fv.c_str(), rel.version.c_str()));
	}
	progress(980);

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
		meta += "\"installer\":\"FuInstaller 1.0.0\"";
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
		}
	}
	if (!detailWarning.empty()) status(detailWarning);
	progress(1000);
	out.ok = true;
	out.installDir = dir;
	return out;
}
