// Définit les GUID Media Foundation / D3D utilisés (évite de dépendre de bibliothèques d'UUID
// absentes de certaines chaînes MinGW). Sous MSVC, les définitions « selectany » cohabitent avec mfuuid.lib.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <windows.h>
#include <initguid.h>
#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wmcodecdsp.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wincodec.h>
#include <mmdeviceapi.h>
