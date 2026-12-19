// FuInstaller - MiaoUI (MiaoUILite) portable installer for FuFumidi
// Visual language follows MToolBox (dark olive-gray panels, rounded cards, muted accents).
#include "Mui.h"
#include "installer.h"
#include "strutil.h"
#include <thread>
#include <mutex>
#include <atomic>
#include <chrono>
#include <cmath>
#include <vector>
#include <shobjidl.h>
#include <shlobj.h>
#include <objbase.h>
#include <dwmapi.h>

using namespace Mui;

namespace
{
	// ---------------------------------------------------------------- shared state
	enum class Stage { Resolving, Ready, Installing, Done, Failed };

	struct SharedState
	{
		std::mutex mtx;
		Stage stage = Stage::Resolving;
		bool resolveOk = false;
		bool installing = false;
		std::wstring version;
		std::wstring metaLine;
		std::wstring dateText;
		std::wstring sizeText;
		std::wstring phase;
		std::wstring info;
		std::wstring detail;
		bool detailError = false;
		int progressTarget = 0;
		ReleaseInfo release;
		Source source = Source::GitHub;
		DepsSource depsSource = DepsSource::CN;
		std::wstring installedVersion; // version detected in the chosen install dir (empty = fresh install)
		std::wstring lastInstallDir;
		std::wstring note;
	} g_sh;

	struct Snapshot
	{
		Stage stage = Stage::Resolving;
		bool resolveOk = false;
		std::wstring version, metaLine, dateText, sizeText, phase, info, detail;
		bool detailError = false;
		int progressTarget = 0;
		Source source = Source::GitHub;
		DepsSource depsSource = DepsSource::CN;
		std::wstring installedVersion;
		std::wstring lastInstallDir;
		std::wstring note;
	};

	Snapshot TakeSnapshot()
	{
		std::lock_guard<std::mutex> lk(g_sh.mtx);
		Snapshot s;
		s.stage = g_sh.stage;
		s.resolveOk = g_sh.resolveOk;
		s.version = g_sh.version;
		s.metaLine = g_sh.metaLine;
		s.dateText = g_sh.dateText;
		s.sizeText = g_sh.sizeText;
		s.phase = g_sh.phase;
		s.info = g_sh.info;
		s.detail = g_sh.detail;
		s.detailError = g_sh.detailError;
		s.progressTarget = g_sh.progressTarget;
		s.source = g_sh.source;
		s.depsSource = g_sh.depsSource;
		s.installedVersion = g_sh.installedVersion;
		s.lastInstallDir = g_sh.lastInstallDir;
		s.note = g_sh.note;
		return s;
	}

	std::atomic<int> g_resolveGen{ 0 };
	void LogLine(const std::wstring& s);

	// ---------------------------------------------------------------- UI pointers
	Ctrl::UIControl* g_root = nullptr;
	Ctrl::UIControl* g_content = nullptr;
	Ctrl::UIControl* g_indicator = nullptr;
	Ctrl::UIControl* g_statusDot = nullptr;
	Ctrl::UIControl* g_shimmer = nullptr;
	Ctrl::UILabel* g_stepLabels[4] = {};
	Ctrl::UILabel* g_statusText = nullptr;
	Ctrl::UILabel* g_valVer = nullptr;
	Ctrl::UILabel* g_valDate = nullptr;
	Ctrl::UILabel* g_valSize = nullptr;
	Ctrl::UILabel* g_valSource = nullptr;
	Ctrl::UILabel* g_phaseLabel = nullptr;
	Ctrl::UILabel* g_infoLabel = nullptr;
	Ctrl::UILabel* g_detailLabel = nullptr;
	Ctrl::UIEditBox* g_dirEdit = nullptr;
	Ctrl::UIButton* g_browseBtn = nullptr;
	Ctrl::UIButton* g_installBtn = nullptr;
	Ctrl::UIComBox* g_sourceBox = nullptr;
	Ctrl::UIComBox* g_depsBox = nullptr;
	Ctrl::UIProgressBar* g_prog = nullptr;
	MWindowCtx* g_ctx = nullptr;
	Window::UIWindowBasic* g_base = nullptr;
	std::wstring g_dirText;
	std::atomic<bool> g_tickQueued{ false };

	// All control mutations must happen on MiaoUI's render thread.
	void RunOnUi(std::function<void()> fn)
	{
		if (g_base && g_base->GetRender())
			g_base->GetRender()->RunTask(std::move(fn));
		else
			fn();
	}

	bool g_uiReady = false;
	bool g_suppressSourceEvent = false;

	const int kStepBaseY = 144;
	const int kStepHeight = 40;

	struct UiAnim
	{
		double lastTick = 0;
		double t = 0;
		float intro = 0;
		float progDisp = 0;
		float phaseAnim = 1;
		float shimmerPhase = 0;
		float indicatorY = (float)(kStepBaseY - 1);
		float indicatorTarget = (float)(kStepBaseY - 1);
		int activeStep = -1;
		int lastProgSet = -1;
		std::wstring shownPhase;
		std::wstring cValVer, cValDate, cValSize, cValSource, cInfo, cDetail, cStatus, cBtnText;
		int cBtnEnabled = -1;
		int cPhaseColor = 0;
		int cDotColor = 0;
		int cStatusColor = 0;
		int cBtnAlpha = 255;
		int cProgVisible = -1;
	} g_anim;

	Stage g_prevStage = Stage::Resolving;

	double NowSec()
	{
		return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	float EaseOutCubic(float t)
	{
		t = t < 0 ? 0 : (t > 1 ? 1 : t);
		float u = 1 - t;
		return 1 - u * u * u;
	}

	_m_color MakeColor(int r, int g, int b, int a = 255)
	{
		_m_color c;
		c.r = (_m_byte)r; c.g = (_m_byte)g; c.b = (_m_byte)b; c.a = (_m_byte)a;
		return c;
	}

	// ---------------------------------------------------------------- helpers
	std::wstring PickFolder(HWND owner, const std::wstring& initial)
	{
		IFileOpenDialog* dlg = nullptr;
		if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog, (void**)&dlg)))
			return {};
		FILEOPENDIALOGOPTIONS opts = 0;
		if (SUCCEEDED(dlg->GetOptions(&opts)))
			dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
		dlg->SetTitle(L"选择安装位置");
		dlg->SetOkButtonLabel(L"选择此文件夹");
		if (!initial.empty())
		{
			IShellItem* folder = nullptr;
			if (SUCCEEDED(SHCreateItemFromParsingName(initial.c_str(), nullptr, IID_IShellItem, (void**)&folder)) && folder)
			{
				dlg->SetFolder(folder);
				folder->Release();
			}
		}
		std::wstring result;
		if (SUCCEEDED(dlg->Show(owner)))
		{
			IShellItem* item = nullptr;
			if (SUCCEEDED(dlg->GetResult(&item)) && item)
			{
				PWSTR path = nullptr;
				if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path)
				{
					result = path;
					CoTaskMemFree(path);
				}
				item->Release();
			}
		}
		dlg->Release();
		return result;
	}

	bool IsDirEmptyForUi(const std::wstring& dir)
	{
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
		if (h == INVALID_HANDLE_VALUE) return false;
		bool empty = true;
		do
		{
			if (wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0) { empty = false; break; }
		} while (FindNextFileW(h, &fd));
		FindClose(h);
		return empty;
	}

	void UpdateDirHint()
	{
		if (!g_dirEdit || !g_uiReady) return;
		Snapshot s = TakeSnapshot();
		std::wstring dir = NormalizeInstallPath(g_dirText);
		std::wstring existing = InstalledVersionIn(dir);
		std::wstring hint;
		if (s.stage == Stage::Ready)
		{
			if (!existing.empty())
			{
				int cmp = (!s.version.empty()) ? CompareVersions(existing, s.version) : -1;
				if (s.version.empty())
					hint = L"检测到已有 FuFumidi v" + existing + L"，将原地更新（保留 FuFumidiData）";
				else if (cmp < 0)
					hint = L"检测到 v" + existing + L"，将升级到 v" + s.version + L" · 保留 FuFumidiData，旧版本文件自动清理";
				else if (cmp == 0)
					hint = L"已安装 v" + existing + L"（与最新版相同），将重新安装并保留 FuFumidiData";
				else
					hint = L"已安装 v" + existing + L"（高于远端 v" + s.version + L"），将降级为 v" + s.version + L"（保留 FuFumidiData）";
			}
			else
				hint = L"将新建独立目录，解压完整环境并安装 Python 依赖";
			if (!s.note.empty()) hint = s.note + L" · " + hint;
		}
		std::lock_guard<std::mutex> lk(g_sh.mtx);
		g_sh.installedVersion = existing;
		if (g_sh.stage == Stage::Ready && !g_sh.detailError)
			g_sh.detail = hint;
	}

	// ---------------------------------------------------------------- workers
	void StartResolve(Source src)
	{
		int gen = ++g_resolveGen;
		{
			std::lock_guard<std::mutex> lk(g_sh.mtx);
			g_sh.stage = Stage::Resolving;
			g_sh.resolveOk = false;
			g_sh.source = src;
			g_sh.phase = L"正在获取最新版本…";
			g_sh.info = src == Source::CNB ? L"下载源：CNB（国内镜像）" : L"下载源：GitHub";
			g_sh.detail.clear();
			g_sh.detailError = false;
			g_sh.progressTarget = 0;
			g_sh.note.clear();
			g_sh.version.clear();
			g_sh.metaLine.clear();
			g_sh.dateText.clear();
			g_sh.sizeText.clear();
		}
		std::thread([src, gen]()
		{
			LogLine(L"[worker] resolve start");
			ReleaseInfo rel;
			std::wstring err;
			bool ok = ResolveLatest(src, rel, err);
			LogLine(L"[worker] resolve done ok=" + std::to_wstring(ok ? 1 : 0) + L" ver=" + rel.version + L" err=" + err);
			std::lock_guard<std::mutex> lk(g_sh.mtx);
			if (gen != g_resolveGen.load()) return;
			if (ok)
			{
				g_sh.release = rel;
				g_sh.resolveOk = true;
				g_sh.version = rel.version;
				g_sh.stage = Stage::Ready;
				g_sh.dateText = rel.published.empty() ? L"—" : rel.published;
				g_sh.sizeText = rel.assetSize ? util::SizeText(rel.assetSize) : L"—";
				std::wstring meta;
				if (!rel.published.empty()) meta += rel.published + L"  ·  ";
				if (rel.assetSize) meta += util::SizeText(rel.assetSize) + L"  ·  ";
				meta += (rel.source == Source::CNB) ? L"CNB" : L"GitHub";
				g_sh.metaLine = meta;
				g_sh.phase = L"准备就绪 · 最新版本 v" + rel.version;
				g_sh.info = L"点击右下角「安装」开始";
				g_sh.note = rel.note;
				g_sh.detail.clear();
				g_sh.detailError = false;
			}
			else
			{
				g_sh.resolveOk = false;
				g_sh.stage = Stage::Failed;
				g_sh.version.clear();
				g_sh.metaLine.clear();
				g_sh.phase = L"获取最新版本失败";
				g_sh.info.clear();
				g_sh.detail = err;
				g_sh.detailError = true;
			}
		}).detach();
	}

	void StartInstall(const std::wstring& targetDir)
	{
		ReleaseInfo rel;
		DepsSource depsSrc = DepsSource::CN;
		{
			std::lock_guard<std::mutex> lk(g_sh.mtx);
			if (g_sh.installing || !g_sh.resolveOk) return;
			g_sh.installing = true;
			depsSrc = g_sh.depsSource;
			g_sh.stage = Stage::Installing;
			g_sh.phase = g_sh.installedVersion.empty() ? L"正在准备安装…" : L"正在准备更新…";
			g_sh.info.clear();
			g_sh.detail.clear();
			g_sh.detailError = false;
			g_sh.progressTarget = 0;
			rel = g_sh.release;
		}
		std::thread([rel, targetDir, depsSrc]()
		{
			InstallCallbacks cb;
			cb.onStage = [](const std::wstring& title)
			{
				std::lock_guard<std::mutex> lk(g_sh.mtx);
				g_sh.phase = title;
			};
			cb.onStatus = [](const std::wstring& status)
			{
				std::lock_guard<std::mutex> lk(g_sh.mtx);
				g_sh.info = status;
			};
			cb.onProgress = [](int p)
			{
				std::lock_guard<std::mutex> lk(g_sh.mtx);
				if (p > g_sh.progressTarget) g_sh.progressTarget = p;
			};
			cb.isCanceled = []() { return false; };

			InstallOutcome r = RunInstall(rel, targetDir, depsSrc, cb);
			std::lock_guard<std::mutex> lk(g_sh.mtx);
			g_sh.installing = false;
			if (r.ok)
			{
				g_sh.stage = Stage::Done;
				g_sh.progressTarget = 1000;
				g_sh.detailError = false;
				g_sh.lastInstallDir = r.installDir;
				g_sh.installedVersion = rel.version;
				if (r.upgraded)
				{
					g_sh.phase = L"更新完成";
					if (r.previousVersion.empty())
						g_sh.info = L"FuFumidi 已更新到 v" + rel.version + L"（" + r.installDir + L"）";
					else if (CompareVersions(r.previousVersion, rel.version) == 0)
						g_sh.info = L"FuFumidi v" + rel.version + L" 已重新安装（" + r.installDir + L"）";
					else
						g_sh.info = L"FuFumidi 已从 v" + r.previousVersion + L" 更新到 v" + rel.version;
					g_sh.detail = L"FuFumidiData 已保留，Python 依赖已就绪；点击「启动 FuFumidi」立即运行";
				}
				else
				{
					g_sh.phase = L"安装完成";
					g_sh.info = L"FuFumidi v" + rel.version + L" 已安装到 " + r.installDir;
					g_sh.detail = L"Python 依赖已就绪；点击「启动 FuFumidi」立即运行，目录可整体拷贝或删除";
				}
			}
			else
			{
				g_sh.stage = Stage::Failed;
				g_sh.phase = L"安装失败";
				g_sh.info.clear();
				g_sh.detail = r.error;
				g_sh.detailError = true;
				g_sh.resolveOk = true;
			}
		}).detach();
	}

	void OnInstallClick()
	{
		Snapshot s = TakeSnapshot();
		if (s.stage == Stage::Installing || s.stage == Stage::Resolving) return;
		if (s.stage == Stage::Done)
		{
			std::wstring err;
			if (LaunchInstalled(s.lastInstallDir, err))
			{
				if (g_ctx) g_ctx->Base()->CloseWindow();
			}
			else
			{
				std::lock_guard<std::mutex> lk(g_sh.mtx);
				g_sh.detail = err;
				g_sh.detailError = true;
			}
			return;
		}
		if (s.stage == Stage::Failed && !s.resolveOk)
		{
			StartResolve(s.source);
			return;
		}
		StartInstall(g_dirText.empty() ? DefaultInstallDir() : g_dirText);
	}

	void OnSourceChanged(int index)
	{
		LogLine(L"[ui] source changed index=" + std::to_wstring(index));
		if (!g_uiReady || g_suppressSourceEvent) return;
		Source src = index == 1 ? Source::CNB : Source::GitHub;
		Snapshot s = TakeSnapshot();
		if (s.stage == Stage::Installing) return;
		if (src == s.source && s.stage != Stage::Failed) return;
		StartResolve(src);
	}

	void OnBrowseClick()
	{
		Snapshot s = TakeSnapshot();
		if (s.stage == Stage::Installing) return;
		std::wstring cur = NormalizeInstallPath(g_dirText);
		HWND hwnd = g_ctx ? g_ctx->Base()->GetWindowHandle<HWND>() : nullptr;
		std::wstring picked = PickFolder(hwnd, cur);
		if (picked.empty()) return;
		for (auto& c : picked) if (c == L'/') c = L'\\';
		while (picked.size() > 3 && picked.back() == L'\\') picked.pop_back();
		std::wstring final = picked;
		bool exists = GetFileAttributesW(picked.c_str()) != INVALID_FILE_ATTRIBUTES;
		bool isFuDir = false;
		if (exists)
		{
			std::wstring exe = picked + L"\\FuFumidi.exe";
			isFuDir = GetFileAttributesW(exe.c_str()) != INVALID_FILE_ATTRIBUTES;
			if (!isFuDir && !IsDirEmptyForUi(picked))
				final = picked + L"\\FuFumidi";
		}
		g_dirText = final;
		RunOnUi([final]() { if (g_dirEdit) g_dirEdit->SetCurText(final); });
		UpdateDirHint();
	}

	// UIComBox draws its title with the label's own frame (no text padding attribute),
	// so prepend two spaces to match the edit box's 12px inner padding.
	std::wstring SourceDisplayText(int index)
	{
		return index == 1 ? L"  CNB（国内镜像）" : L"  GitHub";
	}

	std::wstring DepsDisplayText(int index)
	{
		return index == 1 ? L"  官方 PyPI（国外）" : L"  国内镜像（清华 / 阿里）";
	}

	// ---------------------------------------------------------------- animations
	void ApplyLabel(Ctrl::UILabel* label, std::wstring& cache, const std::wstring& text)
	{
		if (!label || cache == text) return;
		cache = text;
		label->SetAttribute(L"text", text);
	}

	void ApplyColor(Ctrl::UILabel* label, int& cache, int r, int g, int b)
	{
		if (!label) return;
		int key = (r << 16) | (g << 8) | b;
		if (cache == key) return;
		cache = key;
		label->SetAttribute(L"fontColor", util::Format(L"%d,%d,%d,255", r, g, b));
	}

	void SetControlColor(Ctrl::UIControl* c, int& cache, int r, int g, int b)
	{
		if (!c) return;
		int key = (r << 16) | (g << 8) | b;
		if (cache == key) return;
		cache = key;
		c->SetAttribute(L"bgColor", util::Format(L"%d,%d,%d,255", r, g, b));
	}

	int StepForStage(const Snapshot& s)
	{
		switch (s.stage)
		{
		case Stage::Resolving: return 0;
		case Stage::Ready: return 1;
		case Stage::Installing: return 2;
		case Stage::Done: return 3;
		case Stage::Failed: return s.resolveOk ? 2 : 0;
		}
		return 0;
	}

	void ApplyButtonState(Snapshot& s)
	{
		if (!g_installBtn) return;
		std::wstring text;
		bool enabled = true;
		switch (s.stage)
		{
		case Stage::Resolving: text = L"请稍候…"; enabled = false; break;
		case Stage::Ready:
			enabled = true;
			if (s.installedVersion.empty()) text = L"安 装";
			else if (s.version.empty()) text = L"更 新";
			else
			{
				int cmp = CompareVersions(s.installedVersion, s.version);
				text = cmp < 0 ? L"升 级" : (cmp == 0 ? L"重新安装" : L"降 级");
			}
			break;
		case Stage::Installing: text = L"安装中…"; enabled = false; break;
		case Stage::Done: text = L"启动 FuFumidi"; enabled = true; break;
		case Stage::Failed: text = L"重 试"; enabled = true; break;
		}
		if (g_anim.cBtnText != text)
		{
			g_anim.cBtnText = text;
			g_installBtn->SetAttribute(L"text", text);
		}
		if (g_anim.cBtnEnabled != (int)enabled)
		{
			g_anim.cBtnEnabled = (int)enabled;
			g_installBtn->SetEnabled(enabled);
		}
		int ba = 255;
		if (s.stage == Stage::Ready)
			ba = 238 + (int)(15 * std::sin(g_anim.t * 1.6));
		if (g_anim.cBtnAlpha != ba)
		{
			g_anim.cBtnAlpha = ba;
			g_installBtn->SetAlpha(ba);
		}
		bool browseEnabled = s.stage != Stage::Installing && s.stage != Stage::Resolving;
		static int browseApplied = -1;
		if (browseApplied != (int)browseEnabled)
		{
			browseApplied = (int)browseEnabled;
			if (g_browseBtn) g_browseBtn->SetEnabled(browseEnabled);
		}
		bool sourceEnabled = s.stage != Stage::Installing;
		static int sourceApplied = -1;
		if (sourceApplied != (int)sourceEnabled)
		{
			sourceApplied = (int)sourceEnabled;
			if (g_sourceBox) g_sourceBox->SetEnabled(sourceEnabled);
			if (g_depsBox) g_depsBox->SetEnabled(sourceEnabled);
		}
	}

	void OnTick()
	{
		if (!g_uiReady) return;
		double now = NowSec();
		double dt = g_anim.lastTick <= 0 ? 0.016 : (now - g_anim.lastTick);
		if (dt > 0.08) dt = 0.08;
		g_anim.lastTick = now;
		g_anim.t += dt;
		const double t = g_anim.t;

		Snapshot s = TakeSnapshot();
		if (s.stage != g_prevStage)
		{
			g_prevStage = s.stage;
			if (s.stage == Stage::Ready) UpdateDirHint();
		}

		// 1) intro: fade + slight rise of the whole content layer
		if (g_anim.intro < 1.0f)
		{
			g_anim.intro += (float)(dt / 0.45);
			if (g_anim.intro > 1.0f) g_anim.intro = 1.0f;
			float e = EaseOutCubic(g_anim.intro);
			int alpha = (int)(255.0f * e);
			int yoff = (int)((1.0f - e) * 10.0f);
			if (g_content)
			{
				g_content->SetAttribute(L"alpha", std::to_wstring(alpha));
				g_content->SetAttribute(L"frame", util::Format(L"0,%d,800,572", yoff));
			}
		}

		// 2) sidebar step indicator: glides smoothly to the active step
		{
			int step = StepForStage(s);
			g_anim.indicatorTarget = (float)(kStepBaseY + step * kStepHeight - 1);
			float k = 1.0f - (float)std::exp(-dt * 8.5f);
			g_anim.indicatorY += (g_anim.indicatorTarget - g_anim.indicatorY) * k;
			if (std::fabs(g_anim.indicatorTarget - g_anim.indicatorY) < 0.4f) g_anim.indicatorY = g_anim.indicatorTarget;
			if (g_indicator)
			{
				g_indicator->SetAttribute(L"frame", util::Format(L"22,%.0f,3,18", g_anim.indicatorY));
				int ia = (int)((224.0 + 26.0 * std::sin(t * 2.0)) * std::min(1.0f, g_anim.intro));
				if (ia < 0) ia = 0;
				if (ia > 255) ia = 255;
				g_indicator->SetAttribute(L"alpha", std::to_wstring(ia));
			}
			if (step != g_anim.activeStep)
			{
				g_anim.activeStep = step;
				for (int i = 0; i < 4; ++i)
				{
					if (!g_stepLabels[i]) continue;
					g_stepLabels[i]->SetAttribute(L"fontColor", i == step ? L"236,237,233,255" : L"138,140,133,255");
				}
			}
		}

		// 3) status dot: gentle breathing while busy
		{
			int r = 88, g = 196, b = 108;
			bool busy = false;
			if (s.stage == Stage::Failed) { r = 230; g = 118; b = 118; }
			else if (s.stage == Stage::Resolving || s.stage == Stage::Installing) { r = 104; g = 150; b = 250; busy = true; }
			else if (s.stage == Stage::Ready) { r = 104; g = 150; b = 250; }
			SetControlColor(g_statusDot, g_anim.cDotColor, r, g, b);
			if (g_statusDot)
			{
				float sp = busy ? 4.4f : 1.7f;
				int baseA = busy ? 228 : 222;
				int amp = busy ? 60 : 30;
				int a = baseA + (int)(amp * std::sin(t * sp));
				if (a < 0) a = 0;
				if (a > 255) a = 255;
				g_statusDot->SetAttribute(L"alpha", std::to_wstring(a));
			}
		}

		// 4) progress bar: smooth chase + subtle shimmer inside the filled part
		{
			float target = (float)s.progressTarget;
			float k = 1.0f - (float)std::exp(-dt * 7.0f);
			g_anim.progDisp += (target - g_anim.progDisp) * k;
			if (std::fabs(target - g_anim.progDisp) < 0.35f) g_anim.progDisp = target;
			int val = (int)std::lround(g_anim.progDisp);
			if (g_prog && val != g_anim.lastProgSet)
			{
				g_anim.lastProgSet = val;
				g_prog->SetCurValue(val);
			}
		}
		if (g_shimmer)
		{
			if (s.stage == Stage::Installing)
			{
				float frac = g_anim.progDisp / 1000.0f;
				float barW = 496.0f * frac;
				float sw = 36.0f;
				g_anim.shimmerPhase += (float)dt * 0.85f;
				if (g_anim.shimmerPhase > 1.25f) g_anim.shimmerPhase = 0.0f;
				if (barW > sw + 2.0f)
				{
					float x = 260.0f + (barW + sw) * g_anim.shimmerPhase - sw;
					if (x < 260.0f) x = 260.0f;
					if (x + sw > 260.0f + barW) x = 260.0f + barW - sw;
					g_shimmer->SetAttribute(L"frame", util::Format(L"%.0f,420,%.0f,8", x, sw));
					g_shimmer->SetAttribute(L"alpha", L"56");
					g_shimmer->SetAttribute(L"visible", L"true");
				}
				else
				{
					g_shimmer->SetAttribute(L"visible", L"false");
				}
			}
			else
			{
				g_shimmer->SetAttribute(L"visible", L"false");
			}
		}

		// 4b) hide the empty progress track before installation starts
		if (g_prog)
		{
			int pv = (s.stage == Stage::Installing || s.stage == Stage::Done) ? 1 : 0;
			if (g_anim.cProgVisible != pv)
			{
				g_anim.cProgVisible = pv;
				g_prog->SetAttribute(L"visible", pv ? L"true" : L"false");
			}
		}

		// 5) phase label: quick fade+rise whenever the phase changes
		if (g_anim.shownPhase != s.phase)
		{
			g_anim.shownPhase = s.phase;
			g_anim.phaseAnim = 0.0f;
			if (g_phaseLabel) g_phaseLabel->SetAttribute(L"text", s.phase);
		}
		if (g_phaseLabel && g_anim.phaseAnim < 1.0f)
		{
			g_anim.phaseAnim += (float)(dt / 0.28);
			if (g_anim.phaseAnim > 1.0f) g_anim.phaseAnim = 1.0f;
			float e = EaseOutCubic(g_anim.phaseAnim);
			int alpha = (int)(255.0f * e);
			int y = 438 + (int)((1.0f - e) * 5.0f);
			g_phaseLabel->SetAttribute(L"alpha", std::to_wstring(alpha));
			g_phaseLabel->SetAttribute(L"frame", util::Format(L"260,%d,360,24", y));
		}

		// 6) text content
		std::wstring valVer, valDate, valSize, valSource, statusText;
		bool haveRelease = (s.stage == Stage::Ready || s.stage == Stage::Installing || s.stage == Stage::Done || (s.stage == Stage::Failed && s.resolveOk));
		if (haveRelease)
		{
			valVer = L"FuFumidi v" + s.version;
			valDate = s.dateText.empty() ? L"—" : s.dateText;
			valSize = s.sizeText.empty() ? L"—" : s.sizeText;
		}
		else
		{
			valVer = s.stage == Stage::Failed ? L"获取失败" : L"正在获取…";
			valDate = L"—";
			valSize = L"—";
		}
		valSource = (s.source == Source::CNB) ? L"CNB" : L"GitHub";
		switch (s.stage)
		{
		case Stage::Resolving: statusText = L"正在连接版本源，获取最新版本…"; break;
		case Stage::Ready: statusText = L"已就绪 · 可以开始安装"; break;
		case Stage::Installing: statusText = L"正在安装，请勿关闭窗口"; break;
		case Stage::Done: statusText = L"安装完成"; break;
		case Stage::Failed: statusText = s.resolveOk ? L"安装失败，可重试" : L"获取版本失败"; break;
		}
		ApplyLabel(g_valVer, g_anim.cValVer, valVer);
		ApplyLabel(g_valDate, g_anim.cValDate, valDate);
		ApplyLabel(g_valSize, g_anim.cValSize, valSize);
		ApplyLabel(g_valSource, g_anim.cValSource, valSource);
		ApplyLabel(g_statusText, g_anim.cStatus, statusText);
		ApplyLabel(g_infoLabel, g_anim.cInfo, s.info);
		ApplyLabel(g_detailLabel, g_anim.cDetail, s.detail);

		if (s.stage == Stage::Failed) ApplyColor(g_statusText, g_anim.cStatusColor, 226, 128, 128);
		else if (s.stage == Stage::Done) ApplyColor(g_statusText, g_anim.cStatusColor, 126, 198, 142);
		else if (s.stage == Stage::Ready) ApplyColor(g_statusText, g_anim.cStatusColor, 142, 168, 232);
		else ApplyColor(g_statusText, g_anim.cStatusColor, 152, 154, 147);

		if (s.stage == Stage::Failed) ApplyColor(g_phaseLabel, g_anim.cPhaseColor, 232, 122, 122);
		else if (s.stage == Stage::Done) ApplyColor(g_phaseLabel, g_anim.cPhaseColor, 122, 205, 138);
		else ApplyColor(g_phaseLabel, g_anim.cPhaseColor, 236, 237, 233);

		if (g_detailLabel)
		{
			static int lastDetailErr = -1;
			if (lastDetailErr != (int)s.detailError)
			{
				lastDetailErr = (int)s.detailError;
				g_detailLabel->SetAttribute(L"fontColor", s.detailError ? L"226,126,126,255" : L"120,122,115,255");
			}
		}
		ApplyButtonState(s);
	}

	// ---------------------------------------------------------------- geometry styles
	void RegisterStyles(UIResourceMgr* mgr)
	{
		mgr->AddGeometryStyle(L"fi_primary", LR"XML(
<part><fill_round rc="0,0,0,0" value="8" color="76,124,240,255" /></part>
<part><fill_round rc="0,0,0,0" value="8" color="98,140,250,255" /></part>
<part><fill_round rc="0,0,0,0" value="8" color="62,105,214,255" /></part>
<part><fill_round rc="0,0,0,0" value="8" color="52,57,62,255" /></part>
)XML");
		mgr->AddGeometryStyle(L"fi_ghost", LR"XML(
<part><fill_round rc="0,0,0,0" value="8" color="44,46,42,255" /><draw_round rc="0,0,0,0" value="8" color="66,69,62,255" width="1" /></part>
<part><fill_round rc="0,0,0,0" value="8" color="56,59,53,255" /><draw_round rc="0,0,0,0" value="8" color="92,96,86,255" width="1" /></part>
<part><fill_round rc="0,0,0,0" value="8" color="38,40,36,255" /><draw_round rc="0,0,0,0" value="8" color="78,82,74,255" width="1" /></part>
<part><fill_round rc="0,0,0,0" value="8" color="36,38,35,255" /><draw_round rc="0,0,0,0" value="8" color="50,52,47,255" width="1" /></part>
)XML");
		mgr->AddGeometryStyle(L"fi_edit", LR"XML(
<part><fill_round rc="0,0,0,0" value="8" color="30,32,29,255" /><draw_round rc="0,0,0,0" value="8" color="62,65,58,255" width="1" /></part>
<part><fill_round rc="0,0,0,0" value="8" color="33,35,32,255" /><draw_round rc="0,0,0,0" value="8" color="82,86,76,255" width="1" /></part>
<part><fill_round rc="0,0,0,0" value="8" color="33,35,32,255" /><draw_round rc="0,0,0,0" value="8" color="104,150,250,255" width="1" /></part>
<part><fill_round rc="0,0,0,0" value="8" color="28,30,27,255" /><draw_round rc="0,0,0,0" value="8" color="48,50,45,255" width="1" /></part>
)XML");
		mgr->AddGeometryStyle(L"fi_combo", LR"XML(
<part><fill_round rc="0,0,0,0" value="8" color="44,46,42,255" /><draw_round rc="0,0,0,0" value="8" color="66,69,62,255" width="1" /></part>
<part><fill_round rc="0,0,0,0" value="8" color="56,59,53,255" /><draw_round rc="0,0,0,0" value="8" color="92,96,86,255" width="1" /></part>
<part><fill_round rc="0,0,0,0" value="8" color="38,40,36,255" /><draw_round rc="0,0,0,0" value="8" color="104,150,250,255" width="1" /></part>
<part><fill_round rc="0,0,0,0" value="8" color="36,38,35,255" /><draw_round rc="0,0,0,0" value="8" color="50,52,47,255" width="1" /></part>
)XML");
		// UIListBox paints its own style with 4 states (normal/hover/pressed/disabled)
		const std::wstring listPart = L"<part><fill_round rc=\"0,0,0,0\" value=\"8\" color=\"38,40,36,255\" /><draw_round rc=\"0,0,0,0\" value=\"8\" color=\"72,76,67,255\" width=\"1\" /></part>";
		std::wstring listXml;
		for (int i = 0; i < 4; ++i) listXml += listPart;
		mgr->AddGeometryStyle(L"fi_combo_list", listXml);
		mgr->AddGeometryStyle(L"fi_combo_item", LR"XML(
<part></part>
<part><fill_round rc="2,1,2,1" value="6" color="52,55,49,255" /></part>
<part><fill_round rc="2,1,2,1" value="6" color="46,49,44,255" /></part>
<part></part>
<part><fill_round rc="2,1,2,1" value="6" color="62,76,112,255" /></part>
<part><fill_round rc="2,1,2,1" value="6" color="70,86,126,255" /></part>
<part><fill_round rc="2,1,2,1" value="6" color="56,68,100,255" /></part>
<part></part>
)XML");
		mgr->AddGeometryStyle(L"fi_progress", LR"XML(
<part><fill_round rc="0,0,0,0" value="4" color="43,46,41,255" /><draw_round rc="0,0,0,0" value="4" color="58,61,54,255" width="1" /></part>
<part><fill_round rc="0,0,0,0" value="4" color="90,141,250,255" /></part>
<part><fill_round rc="0,0,0,0" value="4" color="43,46,41,255" /><draw_round rc="0,0,0,0" value="4" color="58,61,54,255" width="1" /></part>
<part><fill_round rc="0,0,0,0" value="4" color="70,78,90,255" /></part>
)XML");
	}

	// ---------------------------------------------------------------- UI XML
	const wchar_t* kUiXml = LR"XML(
<UIControl size="100%,100%" align="Absolute" bgColor="28,30,27,255">
  <UIControl name="content" frame="0,0,800,572" align="Absolute" alpha="0" bgColor="0,0,0,0">

    <UILabel frame="26,40,180,24" text="FuFumidi" font="Microsoft YaHei UI" fontSize="17" fontBold="true" fontColor="232,233,229,255" />
    <UILabel frame="26,66,180,18" text="便携安装器 v1.0.1" font="Microsoft YaHei UI" fontSize="11" fontColor="140,142,136,255" />

    <UIControl name="indicator" frame="22,143,3,18" align="Absolute" bgColor="90,141,250,255" frameRound="1.5" />
    <UILabel name="step0" frame="44,144,180,22" text="获取最新版本" font="Microsoft YaHei UI" fontSize="13" fontColor="138,140,133,255" />
    <UILabel name="step1" frame="44,184,180,22" text="安装设置" font="Microsoft YaHei UI" fontSize="13" fontColor="138,140,133,255" />
    <UILabel name="step2" frame="44,224,180,22" text="下载与安装" font="Microsoft YaHei UI" fontSize="13" fontColor="138,140,133,255" />
    <UILabel name="step3" frame="44,264,180,22" text="安装完成" font="Microsoft YaHei UI" fontSize="13" fontColor="138,140,133,255" />

    <UILabel frame="26,534,220,18" text="FuFumidi 便携版 · 独立目录" font="Microsoft YaHei UI" fontSize="11" fontColor="106,108,102,255" />

    <UILabel frame="260,26,300,32" text="安装 FuFumidi" font="Microsoft YaHei UI" fontSize="22" fontBold="true" fontColor="235,236,232,255" />
    <UIControl name="statusDot" frame="261,74,8,8" align="Absolute" bgColor="104,150,250,255" frameRound="4" />
    <UILabel name="statusText" frame="276,67,470,22" text="正在连接版本源…" font="Microsoft YaHei UI" fontSize="13" fontColor="150,152,145,255" />

    <UILabel frame="260,102,200,18" text="版本信息" font="Microsoft YaHei UI" fontSize="12" fontColor="118,120,114,255" />
    <UIControl frame="260,128,496,92" align="Absolute" bgColor="37,39,35,255" frameRound="10" frameWidth="1" frameColor="54,57,50,255">
      <UILabel frame="18,18,80,18" text="最新版本" font="Microsoft YaHei UI" fontSize="12" fontColor="140,142,136,255" />
      <UILabel name="valVer" frame="96,15,160,22" text="正在获取…" font="Microsoft YaHei UI" fontSize="14" fontColor="232,233,229,255" />
      <UILabel frame="274,18,70,18" text="发布日期" font="Microsoft YaHei UI" fontSize="12" fontColor="140,142,136,255" />
      <UILabel name="valDate" frame="348,16,140,20" text="—" font="Microsoft YaHei UI" fontSize="13" fontColor="212,214,208,255" />
      <UILabel frame="18,52,80,18" text="安装包大小" font="Microsoft YaHei UI" fontSize="12" fontColor="140,142,136,255" />
      <UILabel name="valSize" frame="96,50,160,20" text="—" font="Microsoft YaHei UI" fontSize="13" fontColor="212,214,208,255" />
      <UILabel frame="274,52,70,18" text="下载源" font="Microsoft YaHei UI" fontSize="12" fontColor="140,142,136,255" />
      <UILabel name="valSource" frame="348,50,140,20" text="GitHub" font="Microsoft YaHei UI" fontSize="13" fontColor="212,214,208,255" />
    </UIControl>

    <UILabel frame="260,234,200,18" text="安装设置" font="Microsoft YaHei UI" fontSize="12" fontColor="118,120,114,255" />
    <UIControl frame="260,260,496,150" align="Absolute" bgColor="37,39,35,255" frameRound="10" frameWidth="1" frameColor="54,57,50,255">
      <UILabel frame="18,12,120,18" text="安装目录" font="Microsoft YaHei UI" fontSize="12" fontColor="140,142,136,255" />
      <UIEditBox name="dirEdit" frame="18,34,378,38" style="fi_edit" autoSize="false" inset="12,9,12,9" />
      <UIButton name="browseBtn" frame="404,34,74,38" style="fi_ghost" autoSize="false" text="浏览…" font="Microsoft YaHei UI" fontSize="13" fontColor="226,228,222,255" textAlign="5" />
      <UILabel frame="18,84,120,18" text="下载源" font="Microsoft YaHei UI" fontSize="12" fontColor="140,142,136,255" />
      <UILabel frame="257,84,120,18" text="依赖源" font="Microsoft YaHei UI" fontSize="12" fontColor="140,142,136,255" />
      <UIComBox name="sourceBox" frame="18,106,221,36" autoSize="false" style="fi_combo" listStyle="fi_combo_list" itemStyle="fi_combo_item" itemHeight="32" menuHeight="76" iFont="Microsoft YaHei UI" iFontSize="13" iFontColor="226,228,222,255" iTextAlign="4" font="Microsoft YaHei UI" fontSize="13" fontColor="228,230,225,255" textAlign="4" inset="14,0,14,0" barWidth="6" button="false" />
      <UIComBox name="depsBox" frame="257,106,221,36" autoSize="false" style="fi_combo" listStyle="fi_combo_list" itemStyle="fi_combo_item" itemHeight="32" menuHeight="76" iFont="Microsoft YaHei UI" iFontSize="13" iFontColor="226,228,222,255" iTextAlign="4" font="Microsoft YaHei UI" fontSize="13" fontColor="228,230,225,255" textAlign="4" inset="14,0,14,0" barWidth="6" button="false" />
      <UILabel frame="211,116,18,16" text="▾" font="Microsoft YaHei UI" fontSize="12" fontColor="140,142,136,255" msgLgnore="true" msgFilter="true" />
      <UILabel frame="450,116,18,16" text="▾" font="Microsoft YaHei UI" fontSize="12" fontColor="140,142,136,255" msgLgnore="true" msgFilter="true" />
    </UIControl>

    <UIProgBar name="prog" frame="260,420,496,8" style="fi_progress" maxValue="1000" value="0" />
    <UIControl name="shimmer" frame="260,420,36,8" align="Absolute" bgColor="255,255,255,255" frameRound="4" alpha="0" visible="false" />

    <UILabel name="phaseLabel" frame="260,438,360,24" text="正在获取最新版本…" font="Microsoft YaHei UI" fontSize="14" fontBold="true" fontColor="235,236,232,255" />
    <UILabel name="infoLabel" frame="260,462,360,18" text="" font="Microsoft YaHei UI" fontSize="12" fontColor="140,142,136,255" />
    <UILabel name="detailLabel" frame="260,486,496,40" text="" font="Microsoft YaHei UI" fontSize="11" fontColor="120,122,115,255" />

    <UIButton name="installBtn" frame="628,438,128,40" style="fi_primary" autoSize="false" text="安 装" font="Microsoft YaHei UI" fontSize="14" fontBold="true" fontColor="255,255,255,255" textAlign="5" />
  </UIControl>
</UIControl>
)XML";

	// ---------------------------------------------------------------- event callback
	bool OnEventProc(MWindowCtx* ctx, UINotifyEvent event, Ctrl::UIControl* control, _m_param param)
	{
		if (!control) return false;
		if (MUIEVENT(Event_Mouse_LClick, L"installBtn"))
		{
			OnInstallClick();
			return true;
		}
		if (MUIEVENT(Event_Mouse_LClick, L"browseBtn"))
		{
			OnBrowseClick();
			return true;
		}
		if (event == Event_ListBox_ItemChanged && control == g_depsBox)
		{
			if (g_depsBox) g_depsBox->SetText(DepsDisplayText((int)param));
			{
				std::lock_guard<std::mutex> lk(g_sh.mtx);
				g_sh.depsSource = ((int)param == 1) ? DepsSource::Global : DepsSource::CN;
			}
			return true;
		}
		if (event == Event_ListBox_ItemChanged && control == g_sourceBox)
		{
			// UIComBox already reset the text to the raw item label; restore the padded form.
			if (g_sourceBox) g_sourceBox->SetText(SourceDisplayText((int)param));
			OnSourceChanged((int)param);
			return true;
		}
		if (MUIEVENT(Event_Edit_TextChanged, L"dirEdit"))
		{
			if (g_dirEdit) g_dirText = g_dirEdit->GetCurText();
			UpdateDirHint();
			return true;
		}
		return false;
	}

	// ---------------------------------------------------------------- headless self test
	void LogLine(const std::wstring& s)
	{
		std::wstring line = L"[" + util::TimeStampLocal() + L"] " + s + L"\n";
		HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
		if (h && h != INVALID_HANDLE_VALUE)
		{
			DWORD wr = 0;
			std::wstring tmp = line;
			WriteConsoleW(h, tmp.data(), (DWORD)tmp.size(), &wr, nullptr);
		}
		wchar_t tmpPath[MAX_PATH] = { 0 };
		GetTempPathW(_countof(tmpPath), tmpPath);
		std::wstring logPath = std::wstring(tmpPath) + L"FuInstaller-headless.log";
		HANDLE hf = CreateFileW(logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (hf != INVALID_HANDLE_VALUE)
		{
			std::string u8 = util::WideToUtf8(line);
			DWORD wr = 0;
			WriteFile(hf, u8.data(), (DWORD)u8.size(), &wr, nullptr);
			CloseHandle(hf);
		}
	}

	int RunHeadless(const std::wstring& cmdLine)
	{
		std::wstring src = L"github", dir;
		auto argValue = [&](const std::wstring& key) -> std::wstring
		{
			size_t p = cmdLine.find(key);
			if (p == std::wstring::npos) return {};
			p += key.size();
			while (p < cmdLine.size() && cmdLine[p] == L' ') ++p;
			if (p < cmdLine.size() && cmdLine[p] == L'"')
			{
				++p;
				size_t e = cmdLine.find(L'"', p);
				return e == std::wstring::npos ? cmdLine.substr(p) : cmdLine.substr(p, e - p);
			}
			size_t e = cmdLine.find(L' ', p);
			return e == std::wstring::npos ? cmdLine.substr(p) : cmdLine.substr(p, e - p);
		};
		std::wstring s = argValue(L"--source");
		if (!s.empty()) src = s;
		dir = argValue(L"--install");
		Source source = (util::ToLower(src) == L"cnb") ? Source::CNB : Source::GitHub;
		std::wstring ds = argValue(L"--deps-source");
		DepsSource depsSource = (util::ToLower(ds) == L"global") ? DepsSource::Global : DepsSource::CN;
		LogLine(L"headless resolve, source=" + std::wstring(source == Source::CNB ? L"cnb" : L"github") + L" deps=" + std::wstring(depsSource == DepsSource::Global ? L"global" : L"cn"));
		ReleaseInfo rel;
		std::wstring err;
		if (!ResolveLatest(source, rel, err))
		{
			LogLine(L"resolve FAILED: " + err);
			return 2;
		}
		LogLine(L"resolved: version=" + rel.version + L" tag=" + rel.tag + L" asset=" + rel.assetName + L" size=" + std::to_wstring(rel.assetSize) + L" url=" + rel.assetUrl);
		if (!rel.note.empty()) LogLine(L"note: " + rel.note);
		if (cmdLine.find(L"--resolve-only") != std::wstring::npos) return 0;
		if (dir.empty()) { LogLine(L"missing --install <dir>"); return 3; }
		InstallCallbacks cb;
		cb.onStage = [](const std::wstring& t) { LogLine(L"[stage] " + t); };
		cb.onStatus = [](const std::wstring& t) { static int n = 0; if (++n % 8 == 0) LogLine(L"  " + t); };
		cb.onProgress = [](int p) { static int last = -1; if (p / 100 != last / 100) { last = p; LogLine(L"  progress " + std::to_wstring(p) + L"/1000"); } };
		cb.isCanceled = []() { return false; };
		InstallOutcome r = RunInstall(rel, dir, depsSource, cb);
		if (r.ok) { LogLine(L"INSTALL OK -> " + r.installDir); return 0; }
		LogLine(L"INSTALL FAILED: " + r.error);
		return 1;
	}
}

int APIENTRY wWinMain(HINSTANCE hInstance, HINSTANCE, LPWSTR lpCmdLine, int)
{
	CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

	std::wstring cmd = lpCmdLine ? lpCmdLine : L"";
	auto cmdArg = [&](const std::wstring& key) -> std::wstring
	{
		size_t p = cmd.find(key);
		if (p == std::wstring::npos) return {};
		p += key.size();
		while (p < cmd.size() && cmd[p] == L' ') ++p;
		if (p < cmd.size() && cmd[p] == L'"')
		{
			++p;
			size_t e = cmd.find(L'"', p);
			return e == std::wstring::npos ? cmd.substr(p) : cmd.substr(p, e - p);
		}
		size_t e = cmd.find(L' ', p);
		return e == std::wstring::npos ? cmd.substr(p) : cmd.substr(p, e - p);
	};
	{
		std::wstring rmDir = cmdArg(L"--rm-dir");
		if (!rmDir.empty())
		{
			RemoveDirTree(rmDir);
			return 0;
		}
		std::wstring zip = cmdArg(L"--local-zip");
		if (!zip.empty()) SetDevLocalZip(zip);
		if (cmd.find(L"--skip-version") != std::wstring::npos) SetDevSkipVersion(true);
	}
	if (cmd.find(L"--headless") != std::wstring::npos)
	{
		int rc = RunHeadless(cmd);
		CoUninitialize();
		return rc;
	}

	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	M_SetLastExceptionNotify();

	MiaoUI engine;
	std::wstring err;
	if (!engine.InitEngine(err, MiaoUI::Render::Gdiplus))
	{
		MessageBoxW(nullptr, (L"FuInstaller 初始化失败：" + err).c_str(), L"FuInstaller", MB_ICONERROR);
		return 1;
	}

	// MiaoUI treats the rect as the *outer* window size (and later rescales it by DPI).
	// 806x601 outer minus the thin frame after stripping WS_THICKFRAME = 800x572 client,
	// matching the fixed layout canvas exactly.
	MWindowCtx* ctx = engine.CreateWindowCtx(UIRect(0, 0, 806, 601), MiaoUI::MWindowType::Normal, L"FuInstaller — FuFumidi 便携版安装程序", true, true);
	if (!ctx) return 1;
	g_ctx = ctx;
	g_base = ctx->Base();

	// Remove the resize frame so the fixed 800x572 layout can never drift.
	{
		HWND hwnd = ctx->Base()->GetWindowHandle<HWND>();
		LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
		style &= ~(WS_THICKFRAME | WS_MAXIMIZEBOX);
		SetWindowLongPtrW(hwnd, GWL_STYLE, style);
		SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
	}

	UIResourceMgr* mgr = ctx->Base()->GetResourceMgr();
	ctx->XML()->LoadDefaultStyle();
	RegisterStyles(mgr);

	ctx->SetEventCallback(OnEventProc);

	bool inited = ctx->InitWindow([](MWindowCtx* c, Ctrl::UIControl* root, XML::MuiXML* xmlUI) -> bool
	{
		g_root = root;
		if (!xmlUI->CreateUIFromXML(root, kUiXml))
		{
			MessageBoxW(nullptr, L"创建界面失败", L"FuInstaller", MB_ICONERROR);
			return false;
		}
		g_content = root->Child<Ctrl::UIControl>(L"content");
		g_indicator = root->Child<Ctrl::UIControl>(L"indicator");
		g_statusDot = root->Child<Ctrl::UIControl>(L"statusDot");
		g_shimmer = root->Child<Ctrl::UIControl>(L"shimmer");
		g_stepLabels[0] = root->Child<Ctrl::UILabel>(L"step0");
		g_stepLabels[1] = root->Child<Ctrl::UILabel>(L"step1");
		g_stepLabels[2] = root->Child<Ctrl::UILabel>(L"step2");
		g_stepLabels[3] = root->Child<Ctrl::UILabel>(L"step3");
		g_statusText = root->Child<Ctrl::UILabel>(L"statusText");
		g_valVer = root->Child<Ctrl::UILabel>(L"valVer");
		g_valDate = root->Child<Ctrl::UILabel>(L"valDate");
		g_valSize = root->Child<Ctrl::UILabel>(L"valSize");
		g_valSource = root->Child<Ctrl::UILabel>(L"valSource");
		g_phaseLabel = root->Child<Ctrl::UILabel>(L"phaseLabel");
		g_infoLabel = root->Child<Ctrl::UILabel>(L"infoLabel");
		g_detailLabel = root->Child<Ctrl::UILabel>(L"detailLabel");
		g_dirEdit = root->Child<Ctrl::UIEditBox>(L"dirEdit");
		g_browseBtn = root->Child<Ctrl::UIButton>(L"browseBtn");
		g_installBtn = root->Child<Ctrl::UIButton>(L"installBtn");
		g_sourceBox = root->Child<Ctrl::UIComBox>(L"sourceBox");
		g_depsBox = root->Child<Ctrl::UIComBox>(L"depsBox");
		g_prog = root->Child<Ctrl::UIProgressBar>(L"prog");

		if (g_dirEdit)
		{
			Ctrl::UILabel::Attribute fs;
			fs.font = L"Microsoft YaHei UI";
			fs.fontSize = 13;
			fs.fontColor = MakeColor(228, 230, 225, 255);
			g_dirEdit->SetFontStyle(fs);
			g_dirText = DefaultInstallDir();
			g_dirEdit->SetCurText(g_dirText);
		}
		if (g_sourceBox)
		{
			g_suppressSourceEvent = true;
			g_sourceBox->DeleteAllItem(true, false);
			Ctrl::ListItem* a = new Ctrl::ListItem();
			a->SetText(L"GitHub");
			g_sourceBox->AddItem(a, -1, false);
			Ctrl::ListItem* b = new Ctrl::ListItem();
			b->SetText(L"CNB（国内镜像）");
			g_sourceBox->AddItem(b, -1, false);
			g_sourceBox->SetCurSelItem(0, false);
			g_sourceBox->SetText(SourceDisplayText(0));
			g_suppressSourceEvent = false;
		}
		if (g_depsBox)
		{
			g_depsBox->DeleteAllItem(true, false);
			Ctrl::ListItem* d0 = new Ctrl::ListItem();
			d0->SetText(L"国内镜像（清华 / 阿里）");
			g_depsBox->AddItem(d0, -1, false);
			Ctrl::ListItem* d1 = new Ctrl::ListItem();
			d1->SetText(L"官方 PyPI（国外）");
			g_depsBox->AddItem(d1, -1, false);
			g_depsBox->SetCurSelItem(0, false);
			g_depsBox->SetText(DepsDisplayText(0));
		}
		g_anim.cValVer = L"正在获取…";
		g_anim.cValDate = L"—";
		g_anim.cValSize = L"—";
		g_anim.cValSource = L"GitHub";
		g_anim.cStatus = L"正在连接版本源…";
		g_anim.cPhaseColor = (235 << 16) | (236 << 8) | 232;
		g_anim.cDotColor = (104 << 16) | (150 << 8) | 250;
		g_uiReady = true;
		return true;
	}, false);

	if (!inited) return 1;

	// window icon + immersive dark title bar + exact client size
	{
		HICON icon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
		HWND hwnd = ctx->Base()->GetWindowHandle<HWND>();

		if (icon)
		{
			SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)icon);
			SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)icon);
		}
		BOOL dark = TRUE;
		DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark));
		DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
		COLORREF caption = RGB(28, 30, 27);
		DwmSetWindowAttribute(hwnd, 35, &caption, sizeof(caption));
	}

	auto* base = ctx->Base();
	base->CenterWindow();
	base->SetRenderMode(true);
	base->SetMaxFPSLimit(60);
	base->ShowWindow(true);
	base->SetTimer(16, [](_m_ptrv, _m_param, _m_ulong)
	{
		if (g_tickQueued.exchange(true)) return;
		RunOnUi([]()
		{
			g_tickQueued.store(false);
			OnTick();
		});
	});

	g_anim.lastTick = 0;
	StartResolve(Source::GitHub);

	ctx->EventLoop();
	CoUninitialize();
	return 0;
}
