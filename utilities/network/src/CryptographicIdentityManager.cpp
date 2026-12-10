#include <CryptographicIdentityManager.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>
#include <openssl/err.h>
#include <DebugLog.h>
#include <filesystem>
#include <memory>
#include <unordered_map>

std::mutex CryptographicIdentityManager::m_mutex{};
EVP_PKEY* CryptographicIdentityManager::m_keyPair{nullptr};

constexpr static const char* KEYS_PAIR_FILE_NAME = "keys.pem";

namespace {
struct CachedCertificateMeta {
    std::filesystem::file_time_type lastWriteTime{};
    time_t notBefore{0};
    time_t notAfter{0};
    std::string fingerprint;
};

std::unordered_map<std::string, CachedCertificateMeta> g_certMetaCache;

std::string FingerprintToHex(const unsigned char* data, const unsigned int length) {
    if (data == nullptr || length == 0) {
        return {};
    }

    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.resize(static_cast<size_t>(length) * 2);
    for (unsigned int i = 0; i < length; ++i) {
        hex[i * 2] = kHex[(data[i] >> 4) & 0x0F];
        hex[i * 2 + 1] = kHex[data[i] & 0x0F];
    }
    return hex;
}

std::string GetFingerprintFromCertificate(const X509* cert) {
    if (cert == nullptr) {
        return {};
    }

    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned int digestLen = 0;
    if (X509_digest(cert, EVP_sha256(), digest, &digestLen) != 1 || digestLen == 0) {
        return {};
    }

    return FingerprintToHex(digest, digestLen);
}

bool LoadAndCacheCertificateMetaLocked(const std::string& pathStr, CachedCertificateMeta& outMeta) {
    std::error_code ec;
    const auto mtime = std::filesystem::last_write_time(pathStr, ec);
    if (ec) {
        g_certMetaCache.erase(pathStr);
        return false;
    }

    const auto it = g_certMetaCache.find(pathStr);
    if (it != g_certMetaCache.end() && it->second.lastWriteTime == mtime) {
        outMeta = it->second;
        return true;
    }

    FILE* fp = fopen(pathStr.c_str(), "rb");
    if (!fp) {
        g_certMetaCache.erase(pathStr);
        return false;
    }

    std::unique_ptr<X509, decltype(&X509_free)> cert(
        PEM_read_X509(fp, nullptr, nullptr, nullptr),
        X509_free
    );
    fclose(fp);

    if (!cert) {
        g_certMetaCache.erase(pathStr);
        return false;
    }

    CachedCertificateMeta meta{};
    meta.lastWriteTime = mtime;
    meta.fingerprint = GetFingerprintFromCertificate(cert.get());

    struct tm tmBefore{};
    struct tm tmAfter{};
    if (ASN1_TIME_to_tm(X509_get0_notBefore(cert.get()), &tmBefore) == 1) {
#ifdef _WIN32
        meta.notBefore = _mkgmtime(&tmBefore);
#else
        meta.notBefore = timegm(&tmBefore);
#endif
    }
    if (ASN1_TIME_to_tm(X509_get0_notAfter(cert.get()), &tmAfter) == 1) {
#ifdef _WIN32
        meta.notAfter = _mkgmtime(&tmAfter);
#else
        meta.notAfter = timegm(&tmAfter);
#endif
    }

    g_certMetaCache[pathStr] = meta;
    outMeta = std::move(meta);
    return true;
}
}

void CryptographicIdentityManager::GenerateCertificate(const std::string_view privateKeyPath, const std::string_view certificatePath) {
    std::lock_guard<std::mutex> lock(m_mutex);

    const std::string privateKeyPathStr(privateKeyPath);
    const std::string certificatePathStr(certificatePath);
    const std::filesystem::path privateKeyRootPath = std::filesystem::path(privateKeyPathStr).parent_path();
    const std::filesystem::path certificateRootPath = std::filesystem::path(certificatePathStr).parent_path();

    if (!privateKeyRootPath.empty()) {
        std::filesystem::create_directories(privateKeyRootPath);
    }
    if (!certificateRootPath.empty()) {
        std::filesystem::create_directories(certificateRootPath);
    }

    const unsigned char* C_value = reinterpret_cast<const unsigned char*>("PL");
    const unsigned char* O_value = reinterpret_cast<const unsigned char*>("LibreConnect");
    const unsigned char* CN_value = reinterpret_cast<const unsigned char*>("localhost");
    constexpr int exp = 60 * 60 * 24 * 30;

    EVP_PKEY* rawPrivateKey = nullptr;
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
        EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr),
        EVP_PKEY_CTX_free
    );
    if (!context ||
        EVP_PKEY_keygen_init(context.get()) <= 0 ||
        EVP_PKEY_CTX_set_ec_paramgen_curve_nid(context.get(), NID_X9_62_prime256v1) <= 0 ||
        EVP_PKEY_keygen(context.get(), &rawPrivateKey) <= 0) {
        Debug::LogError("Failed to generate EC key ({})", GetOpenSSLError());
        return;
    }

    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> privateKey(rawPrivateKey, EVP_PKEY_free);

    FILE* privateKeyFile = fopen(privateKeyPathStr.c_str(), "wb");
    if (!privateKeyFile) {
        Debug::LogError("Failed to open keyfile '{}'", privateKeyPathStr);
        return;
    }
    PEM_write_PrivateKey(privateKeyFile, privateKey.get(), nullptr, nullptr, 0, nullptr, nullptr);
    fclose(privateKeyFile);

    std::unique_ptr<X509, decltype(&X509_free)> certificate(X509_new(), X509_free);
    if (!certificate) {
        Debug::LogError("Failed to allocate X509 certificate ({})", GetOpenSSLError());
        return;
    }

    ASN1_INTEGER_set(X509_get_serialNumber(certificate.get()), 1);
    X509_gmtime_adj(X509_get_notBefore(certificate.get()), 0);
    X509_gmtime_adj(X509_get_notAfter(certificate.get()), exp);
    X509_set_version(certificate.get(), 2);
    X509_set_pubkey(certificate.get(), privateKey.get());

    X509V3_CTX ctx;
    X509V3_set_ctx(&ctx, certificate.get(), certificate.get(), nullptr, nullptr, 0);
    if (X509_EXTENSION* ex = X509V3_EXT_conf_nid(nullptr, &ctx, NID_basic_constraints, "critical,CA:TRUE")) {
        X509_add_ext(certificate.get(), ex, -1);
        X509_EXTENSION_free(ex);
    }

    X509_NAME* name = X509_get_subject_name(certificate.get());
    X509_NAME_add_entry_by_txt(name, "C", MBSTRING_ASC, C_value, -1, -1, 0);
    X509_NAME_add_entry_by_txt(name, "O", MBSTRING_ASC, O_value, -1, -1, 0);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, CN_value, -1, -1, 0);
    X509_set_issuer_name(certificate.get(), name);

    if (!X509_sign(certificate.get(), privateKey.get(), EVP_sha256())) {
        Debug::LogError("Failed to sign certificate ({})", GetOpenSSLError());
        return;
    }

    FILE* certificateFile = fopen(certificatePathStr.c_str(), "wb");
    if (!certificateFile) {
        Debug::LogError("Failed to open certificate file '{}'", certificatePathStr);
        return;
    }
    PEM_write_X509(certificateFile, certificate.get());
    fclose(certificateFile);

    g_certMetaCache.erase(certificatePathStr);
}

bool CryptographicIdentityManager::IsCertificateValid(const std::string_view certificatePath) {
    std::lock_guard<std::mutex> lock(m_mutex);
    constexpr time_t certificateMinimalTimeLeft = 60 * 10;

    CachedCertificateMeta meta{};
    if (!LoadAndCacheCertificateMetaLocked(std::string(certificatePath), meta)) {
        return false;
    }

    const time_t now = time(nullptr);
    const time_t future = now + certificateMinimalTimeLeft;
    return meta.notBefore > 0 && meta.notAfter > 0 && meta.notBefore <= now && meta.notAfter >= future;
}

void CryptographicIdentityManager::LoadOrGenerateKeyPair(const std::filesystem::path& path) {
    std::lock_guard<std::mutex> lock(m_mutex);

    if (m_keyPair != nullptr) {
        return;
    }

    const std::string keysPath = (path / KEYS_PAIR_FILE_NAME).string();

    if (std::filesystem::exists(keysPath)) {
        FILE* file = fopen(keysPath.c_str(), "rb");
        if (file) {
            m_keyPair = PEM_read_PrivateKey(file, nullptr, nullptr, nullptr);
            fclose(file);
            if (m_keyPair) {
                return;
            }
            Debug::LogError("Failed to read private key: {}", GetOpenSSLError());
        }
    }

    constexpr int bits = 2048;
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
        EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr),
        EVP_PKEY_CTX_free
    );
    if (!context ||
        EVP_PKEY_keygen_init(context.get()) <= 0 ||
        EVP_PKEY_CTX_set_rsa_keygen_bits(context.get(), bits) <= 0 ||
        EVP_PKEY_keygen(context.get(), &m_keyPair) <= 0) {
        Debug::LogError("OpenSSL error: {}", GetOpenSSLError());
    }

    if (m_keyPair) {
        std::filesystem::create_directories(path);
        FILE* file = fopen(keysPath.c_str(), "wb");
        if (file) {
            PEM_write_PrivateKey(file, m_keyPair, nullptr, nullptr, 0, nullptr, nullptr);
            fclose(file);
        } else {
            Debug::LogError("Failed to save private key");
        }
    }
}

bool CryptographicIdentityManager::SavePeerCertificate(const std::string_view certificatePath, SSLSocket& socket) {
    return SavePeerCertificate(certificatePath, &socket);
}

bool CryptographicIdentityManager::SavePeerCertificate(const std::string_view certificatePath, SSLSocket* socket) {
    if (socket == nullptr) {
        Debug::LogError("Socket is null");
        return false;
    }

    const SSL* nativeHandler = socket->native_handle();
    const std::unique_ptr<X509, decltype(&X509_free)> certificate(SSL_get1_peer_certificate(nativeHandler), X509_free);

    if (!certificate) {
        Debug::LogWarning("No certificate presented by peer");
        return false;
    }

    const std::filesystem::path path(certificatePath);
    std::error_code errorCode;
    std::filesystem::create_directories(path.parent_path(), errorCode);

    if (errorCode) {
        Debug::LogError("Filesystem error ({}): {}", errorCode.value(), errorCode.message());
        return false;
    }

    const std::string pathStr = path.string();
    std::unique_ptr<BIO, decltype(&BIO_free)> bioGuard(BIO_new_file(pathStr.c_str(), "wb"), BIO_free);
    if (!bioGuard) {
        Debug::LogError("Failed to open BIO file: {}", pathStr);
        return false;
    }

    if (!PEM_write_bio_X509(bioGuard.get(), certificate.get())) {
        Debug::LogError("Failed to write certificate: {}", GetOpenSSLError());
        return false;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    g_certMetaCache.erase(pathStr);
    return true;
}

std::string CryptographicIdentityManager::GetPeerCertificateFingerprint(SSLSocket& socket) {
    return GetPeerCertificateFingerprint(&socket);
}

std::string CryptographicIdentityManager::GetPeerCertificateFingerprint(SSLSocket* socket) {
    if (socket == nullptr) {
        Debug::LogError("Socket is null");
        return {};
    }

    const SSL* nativeHandler = socket->native_handle();
    const std::unique_ptr<X509, decltype(&X509_free)> certificate(SSL_get1_peer_certificate(nativeHandler), X509_free);
    return GetFingerprintFromCertificate(certificate.get());
}

std::string CryptographicIdentityManager::GetCertificateFingerprint(const std::string_view certificatePath) {
    std::lock_guard<std::mutex> lock(m_mutex);

    CachedCertificateMeta meta{};
    if (!LoadAndCacheCertificateMetaLocked(std::string(certificatePath), meta)) {
        return {};
    }
    return meta.fingerprint;
}

std::string CryptographicIdentityManager::GetPublicKey() {
    std::lock_guard<std::mutex> lock(m_mutex);

    if (m_keyPair == nullptr) {
        Debug::LogError("Failed to get public key: key pair wasn't loaded!");
        return "";
    }

    std::unique_ptr<BIO, decltype(&BIO_free)> publicKeyBio(BIO_new(BIO_s_mem()), BIO_free);
    if (!publicKeyBio || !PEM_write_bio_PUBKEY(publicKeyBio.get(), m_keyPair)) {
        Debug::LogError("OpenSSL error: {}", GetOpenSSLError());
        return "";
    }

    BUF_MEM* buffer = nullptr;
    BIO_get_mem_ptr(publicKeyBio.get(), &buffer);
    return std::string(buffer->data, buffer->length);
}

std::string CryptographicIdentityManager::GenerateRandomChallenge(const size_t size) {
    std::lock_guard<std::mutex> lock(m_mutex);

    std::string challengeString;
    challengeString.resize(size);

    if (RAND_bytes(reinterpret_cast<unsigned char*>(challengeString.data()), static_cast<int>(size)) != 1) {
        Debug::LogError("OpenSSL error: {}", GetOpenSSLError());
    }

    return challengeString;
}

std::string CryptographicIdentityManager::SignChallenge(const std::string& challengeString) {
    std::lock_guard<std::mutex> lock(m_mutex);

    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!context ||
        EVP_DigestSignInit(context.get(), nullptr, EVP_sha256(), nullptr, m_keyPair) <= 0 ||
        EVP_DigestSignUpdate(context.get(), challengeString.data(), challengeString.size()) <= 0) {
        Debug::LogError("OpenSSL error: {}", GetOpenSSLError());
        return "";
    }

    size_t size = 0;
    if (EVP_DigestSignFinal(context.get(), nullptr, &size) <= 0) {
        Debug::LogError("OpenSSL error: {}", GetOpenSSLError());
        return "";
    }

    std::string result;
    result.resize(size);

    if (EVP_DigestSignFinal(context.get(), reinterpret_cast<unsigned char*>(result.data()), &size) <= 0) {
        Debug::LogError("OpenSSL error: {}", GetOpenSSLError());
        return "";
    }

    return result;
}

bool CryptographicIdentityManager::VerifySignature(const std::string& publicKeyString, const std::string& challenge, const std::string& signature) {
    std::lock_guard<std::mutex> lock(m_mutex);

    const std::unique_ptr<BIO, decltype(&BIO_free)> bio(
        BIO_new_mem_buf(publicKeyString.data(), static_cast<int>(publicKeyString.size())),
        BIO_free
    );
    if (!bio) {
        Debug::LogError("OpenSSL error: {}", GetOpenSSLError());
        return false;
    }

    const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> publicKey(
        PEM_read_bio_PUBKEY(bio.get(), nullptr, nullptr, nullptr),
        EVP_PKEY_free
    );
    if (!publicKey) {
        Debug::LogError("OpenSSL error: {}", GetOpenSSLError());
        return false;
    }

    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!context ||
        EVP_DigestVerifyInit(context.get(), nullptr, EVP_sha256(), nullptr, publicKey.get()) <= 0 ||
        EVP_DigestVerifyUpdate(context.get(), challenge.data(), challenge.size()) <= 0) {
        Debug::LogError("OpenSSL error: {}", GetOpenSSLError());
        return false;
    }

    const int ok = EVP_DigestVerifyFinal(context.get(), reinterpret_cast<const unsigned char*>(signature.data()), signature.size());
    return ok == 1;
}

std::string CryptographicIdentityManager::GetOpenSSLError() {
    const unsigned long err = ERR_get_error();

    if (err == 0)
        return "Unknown OpenSSL error (no error on queue)";

    char errBuf[256];
    ERR_error_string_n(err, errBuf, sizeof(errBuf));
    return std::string(errBuf);
}
