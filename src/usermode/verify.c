// ---------------------------------------------------------------------------
// verify.c - проверка Authenticode-подписи sys и cat перед установкой.
//
// Проверка идёт через WinVerifyTrust с WTD_UI_NONE: установщик не показывает
// диалогов и не ходит в сеть за цепочкой (WTD_CACHE_ONLY_URL_RETRIEVAL), потому
// что сертификат самоподписанный и уже лежит в LocalMachine\ROOT.
// ---------------------------------------------------------------------------

#include "spoofpc.h"
#include <strsafe.h>
#include <wintrust.h>
#include <softpub.h>

static void SpoofVerifyReasonFromStatus(LONG Status, wchar_t *Reason, size_t ReasonChars)
{
    const wchar_t *text = NULL;

    switch ((DWORD)Status) {
    case TRUST_E_NOSIGNATURE:
        text = L"файл без подписи (TRUST_E_NOSIGNATURE)";
        break;
    case TRUST_E_SUBJECT_FORM_UNKNOWN:
    case TRUST_E_PROVIDER_UNKNOWN:
        text = L"неизвестный формат подписи";
        break;
    case TRUST_E_EXPLICIT_DISTRUST:
        text = L"подпись явно запрещена политикой (TRUST_E_EXPLICIT_DISTRUST)";
        break;
    case TRUST_E_SUBJECT_NOT_TRUSTED:
        text = L"издатель не доверен (TRUST_E_SUBJECT_NOT_TRUSTED)";
        break;
    case CRYPT_E_SECURITY_SETTINGS:
        text = L"подпись нарушает настройки безопасности (CRYPT_E_SECURITY_SETTINGS)";
        break;
    case CERT_E_UNTRUSTEDROOT:
        text = L"корневой сертификат не доверен (CERT_E_UNTRUSTEDROOT)";
        break;
    case TRUST_E_BAD_DIGEST:
        text = L"хеш не совпадает с подписью (TRUST_E_BAD_DIGEST)";
        break;
    case CERT_E_REVOKED:
        text = L"сертификат отозван";
        break;
    case CERT_E_EXPIRED:
        text = L"сертификат просрочен";
        break;
    default:
        break;
    }

    if (text != NULL) {
        (void)StringCchCopyW(Reason, ReasonChars, text);
        return;
    }
    (void)StringCchPrintfW(Reason, ReasonChars, L"WinVerifyTrust вернул 0x%08lX",
                           (unsigned long)Status);
}

BOOL SpoofVerifyFile(const wchar_t *Path, wchar_t *Reason, size_t ReasonChars)
{
    WINTRUST_FILE_INFO fileInfo;
    WINTRUST_DATA trustData;
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    LONG status;

    if (Reason != NULL && ReasonChars > 0) {
        Reason[0] = L'\0';
    }
    if (Path == NULL) {
        return FALSE;
    }

    ZeroMemory(&fileInfo, sizeof(fileInfo));
    fileInfo.cbStruct = sizeof(fileInfo);
    fileInfo.pcwszFilePath = Path;
    fileInfo.hFile = NULL;
    fileInfo.pgKnownSubject = NULL;

    ZeroMemory(&trustData, sizeof(trustData));
    trustData.cbStruct = sizeof(trustData);
    trustData.pPolicyCallbackData = NULL;
    trustData.pSignatureSettings = NULL;
    trustData.dwUIChoice = WTD_UI_NONE;
    trustData.fdwRevocationChecks = WTD_REVOKE_NONE;
    trustData.dwUnionChoice = WTD_CHOICE_FILE;
    trustData.pFile = &fileInfo;
    trustData.dwStateAction = WTD_STATEACTION_VERIFY;
    // Только локальный кеш: установка не должна зависеть от доступности сети.
    trustData.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL | WTD_SAFER_FLAG;
    trustData.dwUIContext = 0;

    status = WinVerifyTrust(NULL, &action, &trustData);

    // Состояние проверки надо закрыть в любом случае, иначе Wintrust течёт.
    trustData.dwStateAction = WTD_STATEACTION_CLOSE;
    (void)WinVerifyTrust(NULL, &action, &trustData);

    if (status == ERROR_SUCCESS) {
        return TRUE;
    }
    if (Reason != NULL && ReasonChars > 0) {
        SpoofVerifyReasonFromStatus(status, Reason, ReasonChars);
    }
    return FALSE;
}
