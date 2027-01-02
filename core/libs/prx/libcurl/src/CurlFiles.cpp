#include "prx/libc/include/AppArchive.hpp"
#include "prx/libc/include/General.hpp"

#include <mbedtls/pk.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/x509.h>
#include <mbedtls/x509_crl.h>
#include <mbedtls/x509_crt.h>

#include <cstddef>
#include <cstring>
#include <filesystem>
#include <new>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <cerrno>
#include <cstdio>
#include <cwchar>
#include <memory>

#include <io.h>
#include <windows.h>
#endif

namespace {

std::filesystem::path HostPath(const char* name) {
    return std::filesystem::path(reinterpret_cast<const char8_t*>(name));
}

class CredentialFile {
public:
    CredentialFile() = default;
    CredentialFile(const CredentialFile&) = delete;
    CredentialFile& operator=(const CredentialFile&) = delete;

    ~CredentialFile() {
        mbedtls_platform_zeroize(bytes.data(), bytes.size());
    }

    int LoadArchived(const AppArchiveNode& node) {
        if (node.Directory || node.Size >= bytes.max_size()) return MBEDTLS_ERR_PK_FILE_IO_ERROR;
        length = static_cast<std::size_t>(node.Size);
        bytes.resize(length + 1);
        if (AppArchiveRead_nid_no_patch(node.Handle, 0, bytes.data(), length) != length) return MBEDTLS_ERR_PK_FILE_IO_ERROR;
        CountTerminator();
        return 0;
    }

#ifdef _WIN32
    int Load(const std::filesystem::path& path) {
        const std::unique_ptr<std::FILE, int (*)(std::FILE*)> file(::_wfopen(path.c_str(), L"rb"), std::fclose);
        if (!file) return MBEDTLS_ERR_PK_FILE_IO_ERROR;
        std::setvbuf(file.get(), nullptr, _IONBF, 0);
        if (std::fseek(file.get(), 0, SEEK_END) != 0) return MBEDTLS_ERR_PK_FILE_IO_ERROR;
        const long end = std::ftell(file.get());
        if (end < 0 || std::fseek(file.get(), 0, SEEK_SET) != 0) return MBEDTLS_ERR_PK_FILE_IO_ERROR;
        length = static_cast<std::size_t>(end);
        bytes.resize(length + 1);
        if (std::fread(bytes.data(), 1, length, file.get()) != length) return MBEDTLS_ERR_PK_FILE_IO_ERROR;
        CountTerminator();
        return 0;
    }
#endif

    const unsigned char* Data() const {
        return bytes.data();
    }

    std::size_t Length() const {
        return length;
    }

private:
    void CountTerminator() {
        if (std::strstr(reinterpret_cast<const char*>(bytes.data()), "-----BEGIN ")) ++length;
    }

    std::vector<unsigned char> bytes;
    std::size_t length = 0;
};

template<class TParse>
int ParseArchived(const AppArchiveNode& node, TParse parse) {
    CredentialFile file;
    const int error = file.LoadArchived(node);
    return error ? error : parse(file.Data(), file.Length());
}

#ifdef _WIN32
template<class TParse>
int ParseFile(const std::filesystem::path& path, TParse parse) {
    CredentialFile file;
    const int error = file.Load(path);
    return error ? error : parse(file.Data(), file.Length());
}

int ParseCertificate(mbedtls_x509_crt* chain, const std::filesystem::path& path) {
    return ParseFile(path, [&](const unsigned char* data, std::size_t length) {
        return mbedtls_x509_crt_parse(chain, data, length);
    });
}

int ParseLooseDirectory(mbedtls_x509_crt* chain, const std::filesystem::path& path) {
    std::error_code error;
    int rejected = 0;
    for (std::filesystem::directory_iterator entry(path, error), end; !error && entry != end; entry.increment(error)) {
        std::error_code status;
        if (entry->is_directory(status)) continue;
        const int result = ParseCertificate(chain, entry->path());
        rejected += result < 0 ? 1 : result;
    }
    return error ? MBEDTLS_ERR_X509_FILE_IO_ERROR : rejected;
}
#endif

int ParseArchivedDirectory(mbedtls_x509_crt* chain, const std::filesystem::path& path) {
    std::error_code error;
    std::vector<std::string> loose;
    if (std::filesystem::is_directory(path, error)) {
        for (std::filesystem::directory_iterator entry(path, error), end; !error && entry != end; entry.increment(error)) {
            const auto name = entry->path().filename().u8string();
            loose.emplace_back(name.begin(), name.end());
        }
        if (error) return MBEDTLS_ERR_X509_FILE_IO_ERROR;
    }
    int rejected = 0;
    for (const auto& entry : AppArchiveListUnshadowedDirectory_nid_no_patch(path, loose)) {
        if (entry.Directory) continue;
        const int result = ParseArchived({entry.Handle, false, entry.Size}, [&](const unsigned char* data, std::size_t length) {
            return mbedtls_x509_crt_parse(chain, data, length);
        });
        rejected += result < 0 ? 1 : result;
    }
    return rejected;
}

template<class TParse, class TLoose>
int ParseCredential(const char* name, int allocationError, TParse parse, [[maybe_unused]] TLoose loose) {
    try {
        const auto path = HostPath(name);
        if (AppArchiveOnly_nid_no_patch(path)) {
            AppArchiveNode node{};
            if (!AppArchiveLookup_nid_no_patch(path, &node)) return MBEDTLS_ERR_PK_FILE_IO_ERROR;
            return ParseArchived(node, parse);
        }
#ifdef _WIN32
        return ParseFile(path, parse);
#else
        return loose();
#endif
    } catch (const std::bad_alloc&) {
        return allocationError;
    } catch (const std::runtime_error&) {
        return MBEDTLS_ERR_PK_FILE_IO_ERROR;
    }
}

}

extern "C" {

int CurlHostRename_nid_no_patch(const char* source, const char* destination);
#ifdef _WIN32
extern char* (*Curl_cstrdup)(const char*);
#endif

int CurlRename_nid_no_patch(const char* source, const char* destination) {
    int result = 1;
    try {
        const auto written = HostPath(destination);
        result = CurlHostRename_nid_no_patch(source, destination);
        if (result == 0) RecordWrittenPath_nid_no_patch(written);
    } catch (const std::bad_alloc&) {
    }
    return result;
}

#ifdef _WIN32
int CurlUnlink_nid_no_patch(const char* name) {
    try {
        return ::_wunlink(HostPath(name).c_str());
    } catch (const std::bad_alloc&) {
        errno = ENOMEM;
        return -1;
    }
}

char* CurlHostEnvironment_nid_no_patch(const char* name) {
    try {
        const std::wstring variable = HostPath(name).native();
        std::wstring value;
        for (DWORD needed = ::GetEnvironmentVariableW(variable.c_str(), nullptr, 0); needed > value.size();
             needed = ::GetEnvironmentVariableW(variable.c_str(), value.data(), static_cast<DWORD>(value.size())))
            value.resize(needed);
        value.resize(std::wcslen(value.c_str()));
        if (value.empty()) return nullptr;
        const auto text = std::filesystem::path(value).u8string();
        return Curl_cstrdup(reinterpret_cast<const char*>(text.c_str()));
    } catch (const std::bad_alloc&) {
        return nullptr;
    } catch (const std::filesystem::filesystem_error&) {
        return nullptr;
    }
}

#endif

int CurlParseCertificateFile_nid_no_patch(mbedtls_x509_crt* chain, const char* name) {
    return ParseCredential(name, MBEDTLS_ERR_X509_ALLOC_FAILED, [&](const unsigned char* data, std::size_t length) {
        return mbedtls_x509_crt_parse(chain, data, length);
    }, [&] { return mbedtls_x509_crt_parse_file(chain, name); });
}

int CurlParseCertificateDirectory_nid_no_patch(mbedtls_x509_crt* chain, const char* name) {
    try {
        const auto path = HostPath(name);
        const bool archivedDirectory = AppArchiveHasDirectory_nid_no_patch(path);
        int rejected = 0;
        if (!archivedDirectory || !AppArchiveOnly_nid_no_patch(path)) {
#ifdef _WIN32
            rejected = ParseLooseDirectory(chain, path);
#else
            rejected = mbedtls_x509_crt_parse_path(chain, name);
#endif
        }
        if (rejected < 0 || !archivedDirectory) return rejected;
        const int archived = ParseArchivedDirectory(chain, path);
        return archived < 0 ? archived : rejected + archived;
    } catch (const std::bad_alloc&) {
        return MBEDTLS_ERR_X509_ALLOC_FAILED;
    } catch (const std::runtime_error&) {
        return MBEDTLS_ERR_X509_FILE_IO_ERROR;
    }
}

int CurlParseRevocationFile_nid_no_patch(mbedtls_x509_crl* chain, const char* name) {
    return ParseCredential(name, MBEDTLS_ERR_X509_ALLOC_FAILED, [&](const unsigned char* data, std::size_t length) {
        return mbedtls_x509_crl_parse(chain, data, length);
    }, [&] { return mbedtls_x509_crl_parse_file(chain, name); });
}

int CurlParseKeyFile_nid_no_patch(mbedtls_pk_context* context, const char* name, const char* password,
                                  int (*random)(void*, unsigned char*, std::size_t), void* state) {
    return ParseCredential(name, MBEDTLS_ERR_PK_ALLOC_FAILED, [&](const unsigned char* data, std::size_t length) {
        return mbedtls_pk_parse_key(context, data, length, reinterpret_cast<const unsigned char*>(password),
            password ? std::strlen(password) : 0, random, state);
    }, [&] { return mbedtls_pk_parse_keyfile(context, name, password, random, state); });
}

}
