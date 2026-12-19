// MinGW-w64 compat: <TextServ.h> is missing ITextHost2 / ITextServices2
// (definitions copied from Windows 10 SDK um/TextServ.h).
#pragma once
#if defined(__GNUC__)
#include_next <textserv.h>
#ifndef MINGW_COMPAT_TEXTSERV_EXT
#define MINGW_COMPAT_TEXTSERV_EXT

interface ID2D1RenderTarget;

class ITextHost2 : public ITextHost
{
public:
	virtual BOOL      TxIsDoubleClickPending() = 0;
	virtual HRESULT   TxGetWindow(HWND* phwnd) = 0;
	virtual HRESULT   TxSetForegroundWindow() = 0;
	virtual HPALETTE  TxGetPalette() = 0;
	virtual HRESULT   TxGetEastAsianFlags(LONG* pFlags) = 0;
	virtual HCURSOR   TxSetCursor2(HCURSOR hcur, BOOL bText) = 0;
	virtual void      TxFreeTextServicesNotification() = 0;
	virtual HRESULT   TxGetEditStyle(DWORD dwItem, DWORD* pdwData) = 0;
	virtual HRESULT   TxGetWindowStyles(DWORD* pdwStyle, DWORD* pdwExStyle) = 0;
	virtual HRESULT   TxShowDropCaret(BOOL fShow, HDC hdc, LPCRECT prc) = 0;
	virtual HRESULT   TxDestroyCaret() = 0;
	virtual HRESULT   TxGetHorzExtent(LONG* plHorzExtent) = 0;
};

class ITextServices2 : public ITextServices
{
public:
	virtual HRESULT TxGetNaturalSize2(DWORD dwAspect, HDC hdcDraw, HDC hicTargetDev,
		DVTARGETDEVICE* ptd, DWORD dwMode, const SIZEL* psizelExtent,
		LONG* pwidth, LONG* pheight, LONG* pascent) = 0;
	virtual HRESULT TxDrawD2D(ID2D1RenderTarget* pRenderTarget, LPCRECTL lprcBounds,
		LPRECT lprcUpdate, LONG lViewId) = 0;
};
#ifndef TXTBIT_D2DDWRITE
#define TXTBIT_D2DDWRITE 0x1000000
#endif
#endif
#else
#include_next <textserv.h>
#endif
