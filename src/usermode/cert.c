// ---------------------------------------------------------------------------
// cert.c - сертификат подписи пакета.
//
// Для self-signed драйвера нужны два хранилища LocalMachine: ROOT (цепочка
// сходится) и TRUSTED_PUBLISHER (доверие издателю). Оба пишутся только с
// правами администратора, поэтому проверка elevation делается до вызова.
//
// Идентификатор сертификата - SHA1 thumbprint в hex: его понимает и
// CertFindCertificateInStore (CERT_FIND_HASH по умолчанию ищет по SHA1), и
// certutil -delstore в rollback.cmd.
// ---------------------------------------------------------------------------

#include "spoofpc.h"
#include <strsafe.h>
#include <wincrypt.h>

#define SPOOFCERT_HASH_BYTES 20

static const wchar_t *const SpoofCertStores[] = { L"ROOT", L"TRUSTEDPUBLISHER" };
#define SPOOFCERT_STORE_COUNT (sizeof(SpoofCertStores) / sizeof(SpoofCertStores[0]))

static void SpoofHexFromBytes(const BYTE *Data, DWORD Length, wchar_t *Out, size_t OutChars)
{
    DWORD i;

    if (Out == NULL || OutChars == 0) {
        return;
    }
    Out[0] = L'\0';
    for (i = 0; i < Length; i++) {
        wchar_t part[4];

        (void)StringCchPrintfW(part, _countof(part), L"%02X", (unsigned)Data[i]);
        (void)StringCchCatW(Out, OutChars, part);
    }
}

static BOOL SpoofHexToBytes(const wchar_t *Hex, BYTE *Data, DWORD Length)
{
    DWORD i;

    if (Hex == NULL || Data == NULL || wcslen(Hex) < (size_t)Length * 2) {
        return FALSE;
    }
    for (i = 0; i < Length; i++) {
        wchar_t pair[3];
        wchar_t *end = NULL;
        unsigned long value;

        pair[0] = Hex[i * 2];
        pair[1] = Hex[i * 2 + 1];
        pair[2] = L'\0';
        value = wcstoul(pair, &end, 16);
        if (end == NULL || *end != L'\0') {
            return FALSE;
        }
        Data[i] = (BYTE)value;
    }
    return TRUE;
}

// Читает .cer в память: CertCreateCertificateContext работает по сырому DER.
static PCCERT_CONTEXT SpoofCertLoadFromFile(const wchar_t *CerPath, BYTE **Buffer)
{
    HANDLE file;
    LARGE_INTEGER size;
    DWORD read = 0;
    BYTE *data;
    PCCERT_CONTEXT cert;

    *Buffer = NULL;
    file = CreateFileW(CerPath, GENERIC_READ, FILE_SHARE_READ, NULL,
                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        LOG_ERROR(L"не удалось открыть %s: ошибка %lu", CerPath, GetLastError());
        return NULL;
    }
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || size.QuadPart > 1024 * 1024) {
        LOG_ERROR(L"%s: неподходящий размер файла", CerPath);
        CloseHandle(file);
        return NULL;
    }

    data = (BYTE *)malloc((size_t)size.QuadPart);
    if (data == NULL) {
        LOG_ERROR(L"не хватает памяти для %s", CerPath);
        CloseHandle(file);
        return NULL;
    }
    if (!ReadFile(file, data, (DWORD)size.QuadPart, &read, NULL) ||
        read != (DWORD)size.QuadPart) {
        LOG_ERROR(L"не удалось прочитать %s: ошибка %lu", CerPath, GetLastError());
        free(data);
        CloseHandle(file);
        return NULL;
    }
    CloseHandle(file);

    cert = CertCreateCertificateContext(X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
                                        data, read);
    if (cert == NULL) {
        LOG_ERROR(L"%s не похож на сертификат: ошибка %lu", CerPath, GetLastError());
        free(data);
        return NULL;
    }
    *Buffer = data;
    return cert;
}

static BOOL SpoofCertThumbprintOfContext(PCCERT_CONTEXT Cert,
                                         wchar_t *Thumbprint,
                                         size_t ThumbChars)
{
    BYTE hash[SPOOFCERT_HASH_BYTES];
    DWORD size = sizeof(hash);

    if (!CertGetCertificateContextProperty(Cert, CERT_SHA1_HASH_PROP_ID, hash, &size) ||
        size != SPOOFCERT_HASH_BYTES) {
        LOG_ERROR(L"не удалось получить thumbprint: ошибка %lu", GetLastError());
        return FALSE;
    }
    SpoofHexFromBytes(hash, (DWORD)size, Thumbprint, ThumbChars);
    return TRUE;
}

BOOL SpoofCertThumbprintFromFile(const wchar_t *CerPath,
                                 wchar_t *Thumbprint,
                                 size_t ThumbChars)
{
    BYTE *raw = NULL;
    PCCERT_CONTEXT cert;
    BOOL ok;

    cert = SpoofCertLoadFromFile(CerPath, &raw);
    if (cert == NULL) {
        return FALSE;
    }
    ok = SpoofCertThumbprintOfContext(cert, Thumbprint, ThumbChars);
    CertFreeCertificateContext(cert);
    free(raw);
    return ok;
}

BOOL SpoofCertImport(const wchar_t *CerPath,
                     wchar_t *Thumbprint,
                     size_t ThumbChars)
{
    BYTE *raw = NULL;
    PCCERT_CONTEXT cert;
    BOOL ok = TRUE;
    size_t i;

    cert = SpoofCertLoadFromFile(CerPath, &raw);
    if (cert == NULL) {
        return FALSE;
    }
    if (!SpoofCertThumbprintOfContext(cert, Thumbprint, ThumbChars)) {
        CertFreeCertificateContext(cert);
        free(raw);
        return FALSE;
    }
    LOG_INFO(L"сертификат %s, thumbprint %s", CerPath, Thumbprint);

    for (i = 0; i < SPOOFCERT_STORE_COUNT; i++) {
        HCERTSTORE store;
        DWORD error;

        store = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0,
                              CERT_SYSTEM_STORE_LOCAL_MACHINE,
                              SpoofCertStores[i]);
        if (store == NULL) {
            LOG_ERROR(L"не удалось открыть LocalMachine\\%s: ошибка %lu",
                      SpoofCertStores[i], GetLastError());
            ok = FALSE;
            continue;
        }

        if (CertAddCertificateContextToStore(store, cert,
                                             CERT_STORE_ADD_NEW, NULL)) {
            LOG_INFO(L"сертификат добавлен в LocalMachine\\%s", SpoofCertStores[i]);
        } else {
            error = GetLastError();
            if (error == (DWORD)CRYPT_E_EXISTS) {
                LOG_INFO(L"сертификат уже был в LocalMachine\\%s", SpoofCertStores[i]);
            } else {
                LOG_ERROR(L"не удалось добавить сертификат в LocalMachine\\%s: "
                          L"ошибка %lu", SpoofCertStores[i], error);
                ok = FALSE;
            }
        }
        CertCloseStore(store, 0);
    }

    CertFreeCertificateContext(cert);
    free(raw);
    return ok;
}

static PCCERT_CONTEXT SpoofCertFindInStore(HCERTSTORE Store, const BYTE *Hash)
{
    CRYPT_HASH_BLOB blob;

    blob.cbData = SPOOFCERT_HASH_BYTES;
    blob.pbData = (BYTE *)Hash;

    return CertFindCertificateInStore(Store,
                                      X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
                                      0,
                                      CERT_FIND_HASH,
                                      &blob,
                                      NULL);
}

BOOL SpoofCertIsInstalled(const wchar_t *Thumbprint)
{
    BYTE hash[SPOOFCERT_HASH_BYTES];
    size_t i;

    if (!SpoofHexToBytes(Thumbprint, hash, SPOOFCERT_HASH_BYTES)) {
        LOG_WARN(L"thumbprint %s не разбирается", Thumbprint);
        return FALSE;
    }

    for (i = 0; i < SPOOFCERT_STORE_COUNT; i++) {
        HCERTSTORE store;
        PCCERT_CONTEXT found;

        store = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0,
                              CERT_SYSTEM_STORE_LOCAL_MACHINE |
                              CERT_STORE_READONLY_FLAG,
                              SpoofCertStores[i]);
        if (store == NULL) {
            continue;
        }
        found = SpoofCertFindInStore(store, hash);
        if (found != NULL) {
            CertFreeCertificateContext(found);
            CertCloseStore(store, 0);
            return TRUE;
        }
        CertCloseStore(store, 0);
    }
    return FALSE;
}

BOOL SpoofCertRemove(const wchar_t *Thumbprint)
{
    BYTE hash[SPOOFCERT_HASH_BYTES];
    size_t i;
    BOOL ok = TRUE;

    if (!SpoofHexToBytes(Thumbprint, hash, SPOOFCERT_HASH_BYTES)) {
        LOG_WARN(L"thumbprint %s не разбирается", Thumbprint);
        return FALSE;
    }

    for (i = 0; i < SPOOFCERT_STORE_COUNT; i++) {
        HCERTSTORE store;
        DWORD removed = 0;

        store = CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0,
                              CERT_SYSTEM_STORE_LOCAL_MACHINE,
                              SpoofCertStores[i]);
        if (store == NULL) {
            LOG_WARN(L"не удалось открыть LocalMachine\\%s: ошибка %lu",
                     SpoofCertStores[i], GetLastError());
            continue;
        }

        // В хранилище может лежать несколько копий: удаляем все.
        for (;;) {
            PCCERT_CONTEXT found = SpoofCertFindInStore(store, hash);

            if (found == NULL) {
                break;
            }
            if (!CertDeleteCertificateFromStore(found)) {
                LOG_ERROR(L"не удалось удалить сертификат из LocalMachine\\%s: "
                          L"ошибка %lu", SpoofCertStores[i], GetLastError());
                CertFreeCertificateContext(found);
                ok = FALSE;
                break;
            }
            removed++;
        }

        if (removed > 0) {
            LOG_INFO(L"из LocalMachine\\%s удалено копий: %lu",
                     SpoofCertStores[i], removed);
        } else {
            LOG_INFO(L"в LocalMachine\\%s сертификата не было", SpoofCertStores[i]);
        }
        CertCloseStore(store, 0);
    }
    return ok;
}
