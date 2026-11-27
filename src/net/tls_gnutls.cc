/*
 * This file is open source software, licensed to you under the terms
 * of the Apache License, Version 2.0 (the "License").  See the NOTICE file
 * distributed with this work for additional information regarding copyright
 * ownership.  You may not use this file except in compliance with the License.
 *
 * You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing,
 * software distributed under the License is distributed on an
 * "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
 * KIND, either express or implied.  See the License for the
 * specific language governing permissions and limitations
 * under the License.
 */
/*
 * Copyright 2015 Cloudius Systems
 */
#include "tls-impl.hh"


#include <any>
#include <stdexcept>
#include <system_error>
#include <memory>
#include <span>
#include <unordered_set>
#include <numeric>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <vector>

#include <seastar/util/assert.hh>

#include <netinet/in.h>
#include <sys/stat.h>
#include <gnutls/gnutls.h>
#include <gnutls/x509.h>
#ifdef SEASTAR_HAVE_P11_KIT
#include <gnutls/pkcs11.h>
#include <gnutls/x509-ext.h>
#include <p11-kit/pkcs11.h>
#include <p11-kit/pkcs11x.h>
// Defined by p11-kit 0.23.19 and later.
#ifndef CKA_NSS_SERVER_DISTRUST_AFTER
#define CKA_NSS_SERVER_DISTRUST_AFTER 0xce534373UL
#endif
#endif

#include <seastar/core/internal/fmt.hh>

#include <seastar/core/loop.hh>
#include <seastar/core/reactor.hh>
#include <seastar/core/seastar.hh>
#include <seastar/core/file.hh>
#include <seastar/core/thread.hh>
#include <seastar/core/sstring.hh>
#include <seastar/core/semaphore.hh>
#include <seastar/core/timer.hh>
#include <seastar/core/with_timeout.hh>
#include <seastar/net/tls.hh>
#include "../core/crypto.hh"
#include "tls-impl.hh"
#include "tls_gnutls.hh"
#include <seastar/util/defer.hh>
#include <seastar/util/log.hh>
#include <seastar/util/variant_utils.hh>
#include <seastar/core/fsnotify.hh>

namespace seastar {

using namespace std::string_view_literals;


class blob_wrapper: public gnutls_datum_t {
public:
    blob_wrapper(const tls::blob& in)
            : gnutls_datum_t {
                    reinterpret_cast<uint8_t *>(const_cast<char *>(in.data())),
                    unsigned(in.size()) } {
    }
};

class gnutlsinit {
public:
    gnutlsinit() {
        gnutls_global_init();
    }
    ~gnutlsinit() {
        gnutls_global_deinit();
    }
};

// Helper to ensure gnutls legacy init
// is handled properly with regards to
// object life spans. Could be better,
// this version will not destroy the
// gnutls stack until process exit.
class gnutlsobj {
public:
    gnutlsobj() {
        static gnutlsinit init;
    }
};


// Note: we are not using gnutls++ interfaces, mainly because we
// want to keep _our_ interface reasonably non-gnutls (well...)
// and once we get to this level, their abstractions don't help
// that much anyway. And they are sooo c++98...
class gnutls_error_category : public std::error_category {
public:
    constexpr gnutls_error_category() noexcept : std::error_category{} {}
    const char * name() const noexcept override {
        return "GnuTLS";
    }
    std::string message(int error) const override {
        return gnutls_strerror(error);
    }
};


// Must return the same instance that tls::error_category() resolves to
// (via the crypto provider, tls::gnutls::error_category()), so that errors
// thrown here compare equal to the public category by identity.
static const std::error_category& local_error_category() {
    return tls::gnutls::error_category();
}

// Checks a gnutls return value.
// < 0 -> error.
static void gtls_chk(int res) {
    if (res < 0) {
        throw std::system_error(res, local_error_category());
    }
}

namespace {

// helper for gnutls-functions for receiving a string
// arguments
//  func - the gnutls function that is returning a string (e.g. gnutls_x509_crt_get_issuer_dn)
//  args - the arguments to func that come before the char array's ptr and size args
// returns
//  pair<int, string> - [gnutls error code, extracted string],
//                      in case of no errors, the error code is zero
static auto get_gtls_string = [](auto func, auto... args) noexcept {
    size_t size = 0;
    int ret = func(args..., nullptr, &size);

    // by construction, we expect the SHORT_MEMORY_BUFFER error code here
    if (ret != GNUTLS_E_SHORT_MEMORY_BUFFER) {
        return std::make_pair(ret, sstring{});
    }
    SEASTAR_ASSERT(size != 0);
    auto res = uninitialized_string(size - 1);
    ret = func(args..., res.data(), &size);
    return std::make_pair(ret, res);
};

}

namespace tls {

class gnutls_provider_dh_params_impl : gnutlsobj, public dh_params_impl {
    using level = dh_params::level;

    static gnutls_sec_param_t to_gnutls_level(level l) {
        switch (l) {
            case level::LEGACY: return GNUTLS_SEC_PARAM_LEGACY;
#if GNUTLS_VERSION_NUMBER >= 0x030300
            case level::MEDIUM: return GNUTLS_SEC_PARAM_MEDIUM;
#else
            case level::MEDIUM: return GNUTLS_SEC_PARAM_NORMAL;
#endif
            case level::HIGH: return GNUTLS_SEC_PARAM_HIGH;
            case level::ULTRA: return GNUTLS_SEC_PARAM_ULTRA;
            default:
                throw std::runtime_error(format("Unknown value of dh_params::level: {:d}", static_cast<std::underlying_type_t<level>>(l)));
        }
    }
    using dh_ptr = std::unique_ptr<std::remove_pointer_t<gnutls_dh_params_t>, void(*)(gnutls_dh_params_t)>;

    static dh_ptr new_dh_params() {
        gnutls_dh_params_t params;
        gtls_chk(gnutls_dh_params_init(&params));
        return dh_ptr(params, &gnutls_dh_params_deinit);
    }
public:
    gnutls_provider_dh_params_impl(dh_ptr p)
        : _params(std::move(p))
    {}
    gnutls_provider_dh_params_impl(level lvl)
#if GNUTLS_VERSION_NUMBER >= 0x030506
        : _params(nullptr, &gnutls_dh_params_deinit)
        , _sec_param(to_gnutls_level(lvl))
#else
        : gnutls_provider_dh_params_impl([&] {
            auto bits = gnutls_sec_param_to_pk_bits(GNUTLS_PK_DH, to_gnutls_level(lvl));
            auto ptr = new_dh_params();
            gtls_chk(gnutls_dh_params_generate2(ptr.get(), bits));
            return ptr;
        }())
#endif
    {}
    gnutls_provider_dh_params_impl(const blob& pkcs3, x509_crt_format fmt)
        : gnutls_provider_dh_params_impl([&] {
            auto ptr = new_dh_params();
            blob_wrapper w(pkcs3);
            gtls_chk(gnutls_dh_params_import_pkcs3(ptr.get(), &w, gnutls_x509_crt_fmt_t(fmt)));
            return ptr;
        }())
    {}
    gnutls_provider_dh_params_impl(const gnutls_provider_dh_params_impl& v)
        : gnutls_provider_dh_params_impl([&v] {
            auto ptr = new_dh_params();
            gtls_chk(gnutls_dh_params_cpy(ptr.get(), v));
            return ptr;
        }())
    {}
    ~gnutls_provider_dh_params_impl() = default;

    operator gnutls_dh_params_t() const {
        return _params.get();
    }
#if GNUTLS_VERSION_NUMBER >= 0x030506
    std::optional<gnutls_sec_param_t> sec_param() const {
        return _sec_param;
    }
#endif
private:
    dh_ptr _params;
#if GNUTLS_VERSION_NUMBER >= 0x030506
    std::optional<gnutls_sec_param_t> _sec_param;
#endif
};

}


class tls::x509_cert::impl : gnutlsobj {
public:
    impl()
            : _cert([] {
                gnutls_x509_crt_t cert;
                gtls_chk(gnutls_x509_crt_init(&cert));
                return cert;
            }()) {
    }
    impl(const blob& b, x509_crt_format fmt)
        : impl()
    {
        blob_wrapper w(b);
        gtls_chk(gnutls_x509_crt_import(*this, &w, gnutls_x509_crt_fmt_t(fmt)));
    }
    ~impl() {
        if (_cert != nullptr) {
            gnutls_x509_crt_deinit(_cert);
        }
    }
    operator gnutls_x509_crt_t() const {
        return _cert;
    }

private:
    gnutls_x509_crt_t _cert;
};

tls::x509_cert::x509_cert(shared_ptr<impl> impl)
        : _impl(std::move(impl)) {
}

tls::x509_cert::x509_cert(const blob& b, x509_crt_format fmt)
        : x509_cert(::seastar::make_shared<impl>(b, fmt)) {
}

future<tls::x509_cert> tls::x509_cert::from_file(
        const sstring& filename, x509_crt_format fmt) {
    return read_fully(filename, "x509 certificate").then([fmt](temporary_buffer<char> buf) {
        return make_ready_future<x509_cert>(x509_cert(blob(buf.get(), buf.size()), fmt));
    });
}

// wrapper for gnutls_datum, with raii free
struct gnutls_datum : public gnutls_datum_t {
    gnutls_datum(size_t s) {
        data = reinterpret_cast<unsigned char*>(gnutls_malloc(s));
        if (data == nullptr) {
           throw std::bad_alloc();
        }
        size = s;
    }
    gnutls_datum() {
        data = nullptr;
        size = 0;
    }
    gnutls_datum(const gnutls_datum&) = delete;
    gnutls_datum& operator=(gnutls_datum&& other) {
        if (this == &other) {
            return *this;
        }
        if (data != nullptr) {
            ::gnutls_memset(data, 0, size);
            ::gnutls_free(data);
        }
        data = std::exchange(other.data, nullptr);
        size = std::exchange(other.size, 0);
        return *this;
    }
    ~gnutls_datum() {
        if (data != nullptr) {
            ::gnutls_memset(data, 0, size);
            ::gnutls_free(data);
        }
    }
};

#ifdef SEASTAR_HAVE_P11_KIT
namespace {

// Anchors of the system trust store, read once per process into memory.
//
// When gnutls' system trust is p11-kit's trust module, as on Fedora and RHEL,
// gnutls keeps no certificates: every verification looks the chain up in the
// module, a few PKCS #11 traversals per certificate, and every entry point of the
// module runs under one process-wide mutex. A verification then costs several
// milliseconds, and shards that verify at the same time queue on the mutex inside
// the handshake task.
//
// gnutls verifies against its in-memory anchors first and asks the module only
// when they do not lead to a signer, so the module stays attached as before and a
// copy of its common anchors is added in memory. A chain that verifies against an
// in-memory anchor skips the module's other checks, so only anchors for which
// those checks cannot fail are copied: CAs trusted for TLS server authentication,
// with no extension attached by p11-kit other than their extended key usage and
// no distrust-after date. Everything else (a trusted end-entity certificate, a
// root distrusted for certificates issued after a date, an anchor with attached
// name constraints, an anchor added to the host later) is still verified through
// the module. The module's blocklist is consulted only on that path, so nothing
// is copied while the blocklist holds anything.
//
// The copy is not refreshed: until the process restarts, a chain to a copied
// anchor keeps verifying after the anchor is removed from the host or a
// certificate of the chain is added to the blocklist, as with a CA bundle file
// loaded at startup. Chains to anchors that are not copied (for instance one
// whose last sent certificate is cross-signed by a root that is not copied)
// still look the issuer up in the module.
using anchors = std::vector<std::vector<uint8_t>>;

std::vector<uint8_t> export_der(gnutls_x509_crt_t crt) {
    gnutls_datum_t der;
    gtls_chk(gnutls_x509_crt_export2(crt, GNUTLS_X509_FMT_DER, &der));
    auto release = defer([&der] () noexcept { gnutls_free(der.data); });
    return std::vector<uint8_t>(der.data, der.data + der.size);
}

// The DER encodings of the CAs gnutls' system trust holds when it is a PKCS #11
// trust module, empty when it is not. The module's URL can be narrower than all
// trusted modules, and iterating the list lists the CAs it trusts under it.
std::set<std::vector<uint8_t>> system_trust_module_cas() {
    gnutls_x509_trust_list_t list;
    gtls_chk(gnutls_x509_trust_list_init(&list, 0));
    auto release = defer([list] () noexcept { gnutls_x509_trust_list_deinit(list, 1); });
    gtls_chk(gnutls_x509_trust_list_add_system_trust(list, 0, 0));
    // gnutls accepts one trust module URL per list, so a second one is refused
    // only when the system trust already set one.
    if (gnutls_x509_trust_list_add_trust_file(list, "pkcs11:", nullptr, GNUTLS_X509_FMT_DER, 0, 0) != GNUTLS_E_INVALID_REQUEST) {
        return {};
    }
    std::set<std::vector<uint8_t>> result;
    gnutls_x509_trust_list_iter_t iter = nullptr;
    auto release_iter = defer([&iter] () noexcept {
        if (iter) {
            gnutls_x509_trust_list_iter_deinit(iter);
        }
    });
    for (;;) {
        gnutls_x509_crt_t crt;
        auto r = gnutls_x509_trust_list_iter_get_ca(list, &iter, &crt);
        if (r == GNUTLS_E_REQUESTED_DATA_NOT_AVAILABLE) {
            return result;
        }
        gtls_chk(r);
        auto release_crt = defer([crt] () noexcept { gnutls_x509_crt_deinit(crt); });
        result.insert(export_der(crt));
    }
}

bool allows_tls_server(std::string_view oid) {
    return oid == GNUTLS_KP_TLS_WWW_SERVER || oid == GNUTLS_KP_ANY;
}

// Whether the module attaches nothing to the anchor but an extended key usage
// that allows TLS server authentication, or nothing at all and the certificate's
// own extended key usage allows it. Anything unexpected, including an error,
// answers false and leaves the anchor to the module.
bool plain_tls_server_anchor(gnutls_pkcs11_obj_t obj, gnutls_x509_crt_t crt) {
    gnutls_x509_ext_st* exts = nullptr;
    unsigned nexts = 0;
    if (gnutls_pkcs11_obj_get_exts(obj, &exts, &nexts, 0) < 0) {
        return false;
    }
    auto release = defer([&] () noexcept {
        for (unsigned i = 0; i < nexts; ++i) {
            gnutls_x509_ext_deinit(&exts[i]);
        }
        gnutls_free(exts);
    });
    std::optional<bool> attached;
    for (unsigned i = 0; i < nexts; ++i) {
        if (std::string_view(exts[i].oid) != GNUTLS_X509EXT_OID_EXTENDED_KEY_USAGE || attached) {
            return false;
        }
        gnutls_x509_key_purposes_t purposes;
        if (gnutls_x509_key_purpose_init(&purposes) < 0) {
            return false;
        }
        auto release_purposes = defer([purposes] () noexcept { gnutls_x509_key_purpose_deinit(purposes); });
        if (gnutls_x509_ext_import_key_purposes(&exts[i].data, purposes, 0) < 0) {
            return false;
        }
        attached = false;
        for (unsigned j = 0; ; ++j) {
            gnutls_datum_t oid;
            if (gnutls_x509_key_purpose_get(purposes, j, &oid) < 0) {
                break;
            }
            if (allows_tls_server(std::string_view(reinterpret_cast<const char*>(oid.data), oid.size))) {
                attached = true;
            }
        }
    }
    if (attached) {
        return *attached;
    }
    for (unsigned i = 0; ; ++i) {
        char oid[128];
        size_t size = sizeof(oid);
        auto r = gnutls_x509_crt_get_key_purpose_oid(crt, i, oid, &size, nullptr);
        if (r == GNUTLS_E_REQUESTED_DATA_NOT_AVAILABLE) {
            return i == 0;
        }
        if (r < 0) {
            return false;
        }
        if (allows_tls_server(std::string_view(oid, size))) {
            return true;
        }
    }
}

// Whether the module has no distrust-after date for the anchor. gnutls has no
// call for it, so the attribute is read from the module directly.
bool no_distrust_after(gnutls_pkcs11_obj_t obj) {
    void* ptr = nullptr;
    void* session = nullptr;
    void* handle = nullptr;
    if (gnutls_pkcs11_obj_get_ptr(obj, &ptr, &session, &handle, nullptr, 0) < 0 || !ptr) {
        return false;
    }
    auto module = static_cast<CK_FUNCTION_LIST*>(ptr);
    auto close = defer([module, session] () noexcept {
        module->C_CloseSession(reinterpret_cast<CK_SESSION_HANDLE>(session));
    });
    unsigned char value[32];
    CK_ATTRIBUTE attr = { CKA_NSS_SERVER_DISTRUST_AFTER, value, sizeof(value) };
    auto rv = module->C_GetAttributeValue(reinterpret_cast<CK_SESSION_HANDLE>(session),
            reinterpret_cast<CK_OBJECT_HANDLE>(handle), &attr, 1);
    if (rv == CKR_ATTRIBUTE_TYPE_INVALID) {
        return true;
    }
    // p11-kit stores CK_FALSE when there is no date.
    return rv == CKR_OK && attr.ulValueLen == 1 && value[0] == 0;
}

// The DER encodings of the anchors to copy, empty when nothing should be copied.
// Throws when the module, or one of the certificates it trusts, cannot be read.
anchors read_plain_anchors() {
    auto system_cas = system_trust_module_cas();
    if (system_cas.empty()) {
        return {};
    }
    constexpr unsigned list_flags = GNUTLS_PKCS11_OBJ_FLAG_PRESENT_IN_TRUSTED_MODULE | GNUTLS_PKCS11_OBJ_FLAG_CRT;

    gnutls_pkcs11_obj_t* objs = nullptr;
    unsigned nobjs = 0;
    gtls_chk(gnutls_pkcs11_obj_list_import_url4(&objs, &nobjs, "pkcs11:", list_flags | GNUTLS_PKCS11_OBJ_FLAG_MARK_DISTRUSTED));
    for (unsigned i = 0; i < nobjs; ++i) {
        gnutls_pkcs11_obj_deinit(objs[i]);
    }
    gnutls_free(objs);
    if (nobjs != 0) {
        return {};
    }

    objs = nullptr;
    nobjs = 0;
    gtls_chk(gnutls_pkcs11_obj_list_import_url4(&objs, &nobjs, "pkcs11:",
            list_flags | GNUTLS_PKCS11_OBJ_FLAG_MARK_CA | GNUTLS_PKCS11_OBJ_FLAG_MARK_TRUSTED));
    auto release = defer([&] () noexcept {
        for (unsigned i = 0; i < nobjs; ++i) {
            gnutls_pkcs11_obj_deinit(objs[i]);
        }
        gnutls_free(objs);
    });
    // A certificate can be in several trusted modules, each attaching its own
    // extensions, so it is copied only when every object holding it qualifies.
    std::map<std::vector<uint8_t>, bool> plain;
    for (unsigned i = 0; i < nobjs; ++i) {
        // An object that cannot be read could be the copy of a certificate that
        // carries restrictions, so then nothing is copied.
        gnutls_x509_crt_t crt;
        gtls_chk(gnutls_x509_crt_init(&crt));
        auto release_crt = defer([crt] () noexcept { gnutls_x509_crt_deinit(crt); });
        gtls_chk(gnutls_x509_crt_import_pkcs11(crt, objs[i]));
        gnutls_datum_t der;
        gtls_chk(gnutls_x509_crt_export2(crt, GNUTLS_X509_FMT_DER, &der));
        auto release_der = defer([&der] () noexcept { gnutls_free(der.data); });
        std::vector<uint8_t> bytes(der.data, der.data + der.size);
        if (!system_cas.contains(bytes)) {
            continue;
        }
        bool ok = plain_tls_server_anchor(objs[i], crt) && no_distrust_after(objs[i]);
        auto it = plain.emplace(std::move(bytes), true).first;
        it->second = it->second && ok;
    }
    anchors result;
    for (auto& [bytes, ok] : plain) {
        if (ok) {
            result.push_back(bytes);
        }
    }
    return result;
}

// Read once, on first use, by whichever shard gets there first; the others wait
// for it rather than read the module at the same time, which would only contend
// on its mutex. The copy only saves time, so when the module cannot be read
// nothing is copied and verification goes through the module alone.
const anchors& plain_system_trust_anchors() {
    static const anchors cached = [] {
        try {
            auto ders = read_plain_anchors();
            tls_log.debug("Verifying against {} anchors of the system trust store in memory", ders.size());
            return ders;
        } catch (...) {
            tls_log.warn("Could not copy the system trust store into memory, verifying through it alone: {}",
                    seastar::formattable(std::current_exception()));
            return anchors{};
        }
    }();
    return cached;
}

// An anchor that cannot be added is left to the module.
void add_anchors(gnutls_certificate_credentials_t creds, const anchors& ders) {
    gnutls_x509_trust_list_t tlist;
    gnutls_certificate_get_trust_list(creds, &tlist);
    for (auto& der : ders) {
        gnutls_x509_crt_t crt;
        if (gnutls_x509_crt_init(&crt) < 0) {
            continue;
        }
        gnutls_datum_t d{const_cast<unsigned char*>(der.data()), unsigned(der.size())};
        // add_cas() takes the certificate, also when it drops a duplicate; it
        // returns how many it took.
        if (gnutls_x509_crt_import(crt, &d, GNUTLS_X509_FMT_DER) < 0
                || gnutls_x509_trust_list_add_cas(tlist, &crt, 1, GNUTLS_TL_NO_DUPLICATES) != 1) {
            gnutls_x509_crt_deinit(crt);
        }
    }
}

}
#endif

namespace tls {

class gnutls_provider_certificate_credentials_impl: public gnutlsobj, public credentials_impl {
public:
    gnutls_provider_certificate_credentials_impl()
            : _creds([] {
                gnutls_certificate_credentials_t xcred;
                gnutls_certificate_allocate_credentials(&xcred);
                if (xcred == nullptr) {
                    throw std::bad_alloc();
                }
                return xcred;
            }()), _priority(nullptr, &gnutls_priority_deinit)
    {}
    ~gnutls_provider_certificate_credentials_impl() {
        if (_creds != nullptr) {
            gnutls_certificate_free_credentials (_creds);
        }
    }

    operator gnutls_certificate_credentials_t() const {
        return _creds;
    }

    void set_x509_trust(const blob& b, x509_crt_format fmt) override {
        blob_wrapper w(b);
        gtls_chk(
                gnutls_certificate_set_x509_trust_mem(_creds, &w,
                        gnutls_x509_crt_fmt_t(fmt)));
    }
    void set_x509_crl(const blob& b, x509_crt_format fmt) override {
        blob_wrapper w(b);
        gtls_chk(
                gnutls_certificate_set_x509_crl_mem(_creds, &w,
                        gnutls_x509_crt_fmt_t(fmt)));
    }
    void set_x509_key(const blob& cert, const blob& key, x509_crt_format fmt) override {
        blob_wrapper w1(cert);
        blob_wrapper w2(key);
        gtls_chk(
                gnutls_certificate_set_x509_key_mem(_creds, &w1, &w2,
                        gnutls_x509_crt_fmt_t(fmt)));
    }
    void set_simple_pkcs12(const blob& b, x509_crt_format fmt,
            const sstring& password) override {
        blob_wrapper w(b);
        gtls_chk(
                gnutls_certificate_set_x509_simple_pkcs12_mem(_creds, &w,
                        gnutls_x509_crt_fmt_t(fmt), password.c_str()));
    }
    void set_dh_params(const tls::dh_params& dh) override {
        auto& gnutls_impl = static_cast<gnutls_provider_dh_params_impl&>(*dh._impl);
#if GNUTLS_VERSION_NUMBER >= 0x030506
        auto sec_param = gnutls_impl.sec_param();
        if (sec_param) {
            gnutls_certificate_set_known_dh_params(*this, *sec_param);
            return;
        }
#endif
        auto cpy = std::make_unique<gnutls_provider_dh_params_impl>(gnutls_impl);
        gnutls_certificate_set_dh_params(*this, *cpy);
        _dh_params = std::move(cpy);
    }
    future<> set_system_trust() override {
        return async([this] {
            gtls_chk(gnutls_certificate_set_x509_system_trust(_creds));
#ifdef SEASTAR_HAVE_P11_KIT
            add_anchors(_creds, plain_system_trust_anchors());
#endif
            _load_system_trust = false; // should only do once, for whatever reason
        });
    }
    void set_client_auth(client_auth ca) override {
        _client_auth = ca;
    }
    client_auth get_client_auth() const {
        return _client_auth;
    }
    void set_session_resume_mode(session_resume_mode m, std::span<const uint8_t> key = {}) override {
        _session_resume_mode = m;
        // (re-)generate session key
        if (m != session_resume_mode::NONE) {
            _session_resume_key = {};
            if (key.empty()) {
                gtls_chk(gnutls_session_ticket_key_generate(&_session_resume_key));
            } else {
                _session_resume_key = gnutls_datum(key.size());
                std::copy(key.begin(), key.end(), _session_resume_key.data);
            }
        }
    }
    session_resume_mode get_session_resume_mode() const {
        return _session_resume_mode;
    }
    const gnutls_datum_t* get_session_resume_key() const {
        return &_session_resume_key;
    }
    void set_priority_string(const sstring& prio) override {
        const char * err = prio.c_str();
        try {
            gnutls_priority_t p;
            gtls_chk(gnutls_priority_init(&p, prio.c_str(), &err));
            _priority.reset(p);
        } catch (...) {
            std::throw_with_nested(std::invalid_argument(std::string("Could not set priority: ") + err));
        }
    }
    gnutls_priority_t get_priority() const {
        return _priority.get();
    }

    void set_dn_verification_callback(dn_callback cb) override {
        _dn_callback = std::move(cb);
    }

    void set_enable_certificate_verification(bool enable) override {
        _enable_certificate_verification = enable;
    }

    void set_alpn_protocols(const std::vector<sstring>& protocols) override {
        _alpn_protocols = protocols;
    }

private:
    friend class credentials_builder;
    friend class session;

    bool need_load_system_trust() const {
        return _load_system_trust;
    }
    future<> maybe_load_system_trust() {
        return with_semaphore(_system_trust_sem, 1, [this] {
            if (!_load_system_trust) {
                return make_ready_future();
            }
            return set_system_trust();
        });
    }

    gnutls_certificate_credentials_t _creds;
    std::unique_ptr<gnutls_provider_dh_params_impl> _dh_params;
    std::unique_ptr<std::remove_pointer_t<gnutls_priority_t>, void(*)(gnutls_priority_t)> _priority;
    client_auth _client_auth = client_auth::NONE;
    session_resume_mode _session_resume_mode = session_resume_mode::NONE;
    semaphore _system_trust_sem {1};
    dn_callback _dn_callback;
    bool _enable_certificate_verification = true;
    gnutls_datum _session_resume_key;
    std::vector<sstring> _alpn_protocols;
};

}



namespace tls {

/**
 * Session wraps gnutls session, and is the
 * actual conduit for an TLS/SSL data flow.
 *
 * We use a connected_socket and its sink/source
 * for IO. Note that we need to keep ownership
 * of these, since we handle handshake etc.
 *
 */
class session : public enable_shared_from_this<session>, public tls::session_impl {
public:
    enum class type
        : uint32_t {
            CLIENT = GNUTLS_CLIENT, SERVER = GNUTLS_SERVER,
    };

    session(type t, shared_ptr<tls::certificate_credentials> creds,
            std::unique_ptr<net::connected_socket_impl> sock, tls_options options = {})
            : _type(t), _sock(std::move(sock)), _creds(static_pointer_cast<gnutls_provider_certificate_credentials_impl>(creds->_impl)),
                    _in(_sock->source()), _out(_sock->sink()),
                    _in_sem(1), _out_sem(1), _options(std::move(options)), _output_pending(
                    make_ready_future<>()), _session([t] {
                gnutls_session_t session;
                gtls_chk(gnutls_init(&session, GNUTLS_NONBLOCK|uint32_t(t)));
                return session;
            }(), &gnutls_deinit) {
        gtls_chk(gnutls_set_default_priority(*this));
        gtls_chk(
                gnutls_credentials_set(*this, GNUTLS_CRD_CERTIFICATE,
                        *_creds));
        if (_type == type::SERVER) {
            switch (_creds->get_client_auth()) {
                case client_auth::NONE:
                default:
                    gnutls_certificate_server_set_request(*this, GNUTLS_CERT_IGNORE);
                    break;
                case client_auth::REQUEST:
                    gnutls_certificate_server_set_request(*this, GNUTLS_CERT_REQUEST);
                    break;
                case client_auth::REQUIRE:
                    gnutls_certificate_server_set_request(*this, GNUTLS_CERT_REQUIRE);
                    break;
            }
            // Maybe set up server session ticket support
            switch (_creds->get_session_resume_mode()) {
                case session_resume_mode::NONE:
                default:
                    break;
                case session_resume_mode::TLS13_SESSION_TICKET:
                    gnutls_session_ticket_enable_server(*this, _creds->get_session_resume_key());
                    break;
            }
        }

        auto prio = _creds->get_priority();
        if (prio) {
            gtls_chk(gnutls_priority_set(*this, prio));
        }

        gnutls_transport_set_ptr(*this, this);
        gnutls_transport_set_vec_push_function(*this, &vec_push_wrapper);
        gnutls_transport_set_pull_function(*this, &pull_wrapper);

        // This would be nice, because we preferably want verification to
        // abort hand shake so peer immediately knows we bailed...
#if GNUTLS_VERSION_NUMBER >= 0x030406
        if (_type == type::CLIENT) {
            gnutls_session_set_verify_function(*this, &verify_wrapper);
        }
#endif
        // if we are a client, check if we have a session ticket to unpack.
        if (_type == type::CLIENT && !_options.session_resume_data.empty()) {
            gtls_chk(gnutls_session_set_data(*this, _options.session_resume_data.data(), _options.session_resume_data.size()));
        }
        _options.session_resume_data.clear(); // no need to keep around

        // ALPN setup
        auto& alpn_protocols = _type == type::CLIENT ? _options.alpn_protocols : _creds->_alpn_protocols;
        if (!alpn_protocols.empty()) {
            std::vector<gnutls_datum_t> alpn_datums;
            alpn_datums.reserve(alpn_protocols.size());
            for (const auto& p_str : alpn_protocols) {
                alpn_datums.push_back({const_cast<unsigned char*>(reinterpret_cast<const unsigned char*>(p_str.data())),
                                       static_cast<unsigned int>(p_str.size())});
            }
            gtls_chk(gnutls_alpn_set_protocols(*this, alpn_datums.data(), alpn_datums.size(), 0));
        }
    }
    session(type t, shared_ptr<certificate_credentials> creds,
            connected_socket sock,
            tls_options options = {})
            : session(t, std::move(creds), net::get_impl::get(std::move(sock)),
                      std::move(options)) {
    }

    ~session() {
        SEASTAR_ASSERT(_output_pending.available());
    }

    typedef temporary_buffer<char> buf_type;

    sstring cert_status_to_string(gnutls_certificate_type_t type, unsigned int status) {
        gnutls_datum_t out;
        gtls_chk(
                gnutls_certificate_verification_status_print(status, type, &out,
                        0));
        sstring s(reinterpret_cast<const char *>(out.data), out.size);
        gnutls_free(out.data);
        return s;
    }

    future<> send_alert(gnutls_alert_level_t level, gnutls_alert_description_t desc) {
        return repeat([this, level, desc]() {
            auto res = gnutls_alert_send(*this, level, desc);
            switch(res) {
            case GNUTLS_E_SUCCESS:
                return wait_for_output().then([] {
                    return make_ready_future<stop_iteration>(stop_iteration::yes);
                });
            case GNUTLS_E_AGAIN:
            case GNUTLS_E_INTERRUPTED:
                return wait_for_output().then([] {
                    return make_ready_future<stop_iteration>(stop_iteration::no);
                });
            default:
                return handle_output_error(res).then([] {
                    return make_ready_future<stop_iteration>(stop_iteration::yes);
                });
            }
        });
    }

    future<> do_handshake_invoke(int (*func)(gnutls_session_t)) {
        if (_type == type::CLIENT && !_options.server_name.empty()) {
            gnutls_server_name_set(*this, GNUTLS_NAME_DNS, _options.server_name.data(), _options.server_name.size());
        }
        try {
            auto res = func(*this);
            if (res < 0) {
                switch (res) {
                case GNUTLS_E_AGAIN:
                    // #453 always wait for output first.
                    // If none is pending, it should be a no-op
                {
                    int dir = gnutls_record_get_direction(*this);
                    return wait_for_output().then([this, dir, func] {
                        // we actually E_AGAIN:ed in a write. Don't
                        // wait for input.
                        if (dir == 1) {
                            return do_handshake_invoke(func);
                        }
                        return wait_for_input().then([this, func] {
                            return do_handshake_invoke(func);
                        });
                    });
                }
                case GNUTLS_E_NO_CERTIFICATE_FOUND:
                    return make_exception_future<>(verification_error("No certificate was found"));
#if GNUTLS_VERSION_NUMBER >= 0x030406
                case GNUTLS_E_CERTIFICATE_ERROR:
                    verify(); // should throw. otherwise, fallthrough
                    [[fallthrough]];
#endif
                default:
                    // Send the handshake error returned by gnutls_handshake()
                    // to the client, as an alert. For example, if the protocol
                    // version requested by the client is not supported, the
                    // "protocol_version" alert is sent.
                    auto alert = gnutls_alert_description_t(gnutls_error_to_alert(res, NULL));
                    return handle_output_error(res).then_wrapped([this, alert = std::move(alert)] (future<> output_future) {
                        return send_alert(GNUTLS_AL_FATAL, alert).then_wrapped([output_future = std::move(output_future)] (future<> f) mutable {
                            // Return to the caller the original handshake error.
                            // If send_alert() *also* failed, ignore that.
                            f.ignore_ready_future();
                            return std::move(output_future);
                        });
                    });
                }
            }
            if (_type == type::CLIENT || _creds->get_client_auth() != client_auth::NONE) {
                verify();
            }
            _connected = true;
            // make sure we reset output_pending
            return wait_for_output();
        } catch (...) {
            auto ep = std::current_exception();
            return wait_for_output().then_wrapped(
                [this, ep = std::move(ep)](future<> f) {
                  f.ignore_ready_future();
                  _error = ep;
                  return make_exception_future<>(ep);
                });
        }
    }
    future<> do_handshake() {
        if (_connected) {
            return make_ready_future<>();
        }
        return do_handshake_invoke(&gnutls_handshake);
    }
    future<> do_handshake_sync(future<> (session::*func)()) {
        // acquire both semaphores to sync both read & write
        return with_semaphore(_in_sem, 1, [this, func] {
            return with_semaphore(_out_sem, 1, [this, func] {
                return std::invoke(func, this).handle_exception([this](auto ep) {
                    if (!_error) {
                        _error = ep;
                    }
                    return make_exception_future<>(_error);
                });
            });
        });
    }
    future<> do_force_rehandshake() {
        return do_handshake_invoke(gnutls_rehandshake);
    }
    future<> force_rehandshake() override {
        if (!_connected) {
            return handshake();
        }
        // Note: only applicable to server.
        if (_type == type::CLIENT) {
            throw std::system_error(GNUTLS_E_INVALID_REQUEST, local_error_category(), "re-handshake only applicable for server socket");
        }
        return do_handshake_sync(&session::do_force_rehandshake);
    }

    future<> handshake() {
        // maybe load system certificates before handshake, in case we
        // have not done so yet...
        if (_creds->need_load_system_trust()) {
            return _creds->maybe_load_system_trust().then([this] {
               return handshake();
            });
        }
        return do_handshake_sync(&session::do_handshake);
    }

    size_t in_avail() const {
        return _input.size();
    }
    bool eof() const {
        return _eof;
    }
    future<> wait_for_input() {
        if (!_input.empty()) {
            return make_ready_future<>();
        }
        return _in.get().then([this](buf_type buf) {
            _eof |= buf.empty();
           _input = std::move(buf);
        }).handle_exception([this](auto ep) {
           _error = ep;
           return make_exception_future(ep);
        });
    }
    future<> wait_for_output() {
        return std::exchange(_output_pending, make_ready_future()).handle_exception([this](auto ep) {
           _error = ep;
           return make_exception_future(ep);
        });
    }

    static session * from_transport_ptr(gnutls_transport_ptr_t ptr) {
        return static_cast<session *>(ptr);
    }
#if GNUTLS_VERSION_NUMBER >= 0x030406
    static int verify_wrapper(gnutls_session_t gs) {
        try {
            from_transport_ptr(gnutls_transport_get_ptr(gs))->verify();
            return 0;
        } catch (...) {
            return GNUTLS_E_CERTIFICATE_ERROR;
        }
    }
#endif
    static ssize_t vec_push_wrapper(gnutls_transport_ptr_t ptr, const giovec_t * iov, int iovcnt) {
        return from_transport_ptr(ptr)->vec_push(iov, iovcnt);
    }
    static ssize_t pull_wrapper(gnutls_transport_ptr_t ptr, void* dst, size_t len) {
        return from_transport_ptr(ptr)->pull(dst, len);
    }

    void verify() {
        if (!_creds->_enable_certificate_verification) {
            return;
        }

        unsigned int status;
        auto res = gnutls_certificate_verify_peers3(*this, _type != type::CLIENT || _options.server_name.empty()
                        ? nullptr : _options.server_name.c_str(), &status);
        if (res == GNUTLS_E_NO_CERTIFICATE_FOUND && _type != type::CLIENT && _creds->get_client_auth() != client_auth::REQUIRE) {
            return;
        }
        if (res < 0) {
            throw std::system_error(res, local_error_category());
        }
        if (status & GNUTLS_CERT_INVALID) {
            auto stat_str = cert_status_to_string(gnutls_certificate_type_get(*this), status);
            auto dn = extract_dn_information();

            // If possible, include issuer/subject info on the cert that failed verification.
            if (dn) {
                std::stringstream ss;
                ss << stat_str;
                if (stat_str.back() != ' ') {
                    ss << ' ';
                }
                ss << "(Issuer=[" << dn->issuer << "], Subject=[" << dn->subject << "])";
                stat_str = ss.str();
            }
            throw verification_error(stat_str);
        }
        if (_creds->_dn_callback) {
            // if the user registered a DN (Distinguished Name) callback
            // then extract subject and issuer from the (leaf) peer certificate and invoke the callback

            auto dn = extract_dn_information();
            SEASTAR_ASSERT(dn.has_value()); // otherwise we couldn't have gotten here

            // a switch here might look overelaborate, however,
            // the compiler will warn us if someone alters the definition of type
            session_type t;
            switch (_type) {
            case type::CLIENT:
                t = session_type::CLIENT;
                break;
            case type::SERVER:
                t = session_type::SERVER;
                break;
            }

            _creds->_dn_callback(t, std::move(dn->subject), std::move(dn->issuer));
        }
    }

    future<temporary_buffer<char>> get() override {
        if (_error) {
            return make_exception_future<temporary_buffer<char>>(_error);
        }
        if (_shutdown || eof()) {
            return make_ready_future<temporary_buffer<char>>();
        }
        if (!_connected) {
            return handshake().then(std::bind(&session::get, this));
        }
        return with_semaphore(_in_sem, 1, std::bind(&session::do_get, this)).then([this](temporary_buffer<char> buf) {
            if (buf.empty() && !eof()) {
                // this must mean we got a re-handshake request.
                // see do_get.
                // We there clear connected flag and return empty in case
                // other side requests re-handshake. Now, someone else could have already dealt with it by the
                // time we are here (continuation reordering). In fact, someone could have dealt with
                // it and set the eof flag also, but in that case we're still eof...
                return handshake().then(std::bind(&session::get, this));
            }
            return make_ready_future<temporary_buffer<char>>(std::move(buf));
        });
    }

    future<temporary_buffer<char>> do_get() {
        // gnutls might have stuff in its buffers.
        auto avail = gnutls_record_check_pending(*this);
        if (avail == 0) {
            // or we might...
            avail = in_avail();
        }
        if (avail != 0) {
            // typically, unencrypted data can get smaller (padding),
            // but not larger.
            temporary_buffer<char> buf(avail);
            auto n = gnutls_record_recv(*this, buf.get_write(), buf.size());
            if (n < 0) {
                switch (n) {
                case GNUTLS_E_AGAIN:
                    // Assume we got this because we read to little underlying
                    // data to finish a tls packet
                    // Our input buffer should be empty now, so just go again
                    return do_get();
                case GNUTLS_E_REHANDSHAKE:
                    // server requests new HS. must release semaphore, so set new state
                    // and return nada.
                    _connected = false;
                    return make_ready_future<temporary_buffer<char>>();
                default:
                    _error = std::make_exception_ptr(std::system_error(n, local_error_category()));
                    return make_exception_future<temporary_buffer<char>>(_error);
                }
            }
            buf.trim(n);
            if (n == 0) {
                _eof = true;
            }
            return make_ready_future<temporary_buffer<char>>(std::move(buf));
        }
        if (eof()) {
            return make_ready_future<temporary_buffer<char>>();
        }
        // No input? wait for out buffers to fill...
        return wait_for_input().then([this] {
            return do_get();
        });
    }

private:
    future<> do_put(std::vector<temporary_buffer<char>> bufs) {
        auto i = bufs.begin();
        auto e = bufs.end();
        return with_semaphore(_out_sem, 1, [this, i, e] {
            SEASTAR_ASSERT(_output_pending.available());
            return do_for_each(i, e, [this](temporary_buffer<char>& b) {
                return do_put_one(b.get(), b.size());
            });
        }).finally([b = std::move(bufs)] {});
    }

    future<> do_put(temporary_buffer<char> buf) {
        auto ptr = buf.get();
        auto size = buf.size();
        return with_semaphore(_out_sem, 1, [this, ptr, size] {
            SEASTAR_ASSERT(_output_pending.available());
            return do_put_one(ptr, size);
        }).finally([b = std::move(buf)] {});
    }

    future<> do_put_one(const char* ptr, size_t size) {
        // #2859
        // Normally, gnutls_record_send will break up data into gnutls_record_get_max_size()
        // sized chunks for us (only processing the first 16k or so of provided buffer).
        // However, if the session is in a re-handshake state, gnutls will
        // make an intermediate alloc to prepend the requested session key
        // to the sent data. This can cause large alloc warnings.
        // To avoid this, we explicitly break the message into
        // block sized parts (same as normal case in gnutls)
        auto max_record_len = gnutls_record_get_max_size(*this);

        size_t off = 0; // here to appease eclipse cdt
        return repeat([this, ptr, size, off, max_record_len]() mutable {
            if (off == size) {
                return make_ready_future<stop_iteration>(stop_iteration::yes);
            }
            auto n = std::min(max_record_len, size - off);
            auto res = gnutls_record_send(*this, ptr + off, n);
            if (res > 0) { // don't really need to check, but...
                off += res;
            }
            // what will we wait for? error or results...
            // NOTE: we _can_ get an EAGAIN here since the
            // addition of force_rehandshake ability (and possibly before)
            // due to the tls buffering. Just wait + retrying should work
            // in all cases.
            auto f = res < 0  && res != GNUTLS_E_AGAIN
                ? handle_output_error(res)
                : wait_for_output()
                ;
            return f.then([] {
                return make_ready_future<stop_iteration>(stop_iteration::no);
            });
        });
    }

public:
    future<> put(std::span<temporary_buffer<char>> bufs) override {
        if (_error) {
            return make_exception_future<>(_error);
        }
        if (_shutdown) {
            return make_exception_future<>(std::system_error(EPIPE, std::system_category()));
        }
        if (!_connected) {
            std::vector<temporary_buffer<char>> p;
            p.reserve(bufs.size());
            p.insert(p.end(), std::make_move_iterator(bufs.begin()), std::make_move_iterator(bufs.end()));
            return handshake().then([this, p = std::move(p)]() mutable {
               return put(std::span(p));
            });
        }

        if (bufs.size() == 1) {
            return do_put(std::move(bufs.front()));
        }

        // We want to make sure that we call gnutls_record_send with as large
        // packets as possible. This is because each call to gnutls_record_send
        // translates to a sendmsg syscall. Further it results in larger TLS
        // records which makes encryption/decryption faster. Hence to avoid
        // cases where we would do an extra syscall for something like a 100
        // bytes header we linearize the packet if it's below the max TLS record
        // size.

        size_t size = std::accumulate(bufs.begin(), bufs.end(), size_t(0), [] (size_t s, const auto& b) { return s + b.size(); });
        if (size <= gnutls_record_get_max_size(*this)) {
            temporary_buffer<char> linear(size);
            char* pos = linear.get_write();
            for (auto& buf : bufs) {
                std::copy_n(buf.get(), buf.size(), pos);
                pos += buf.size();
            }
            return do_put(std::move(linear));
        }

        std::vector<temporary_buffer<char>> p;
        p.reserve(bufs.size());
        p.insert(p.end(), std::make_move_iterator(bufs.begin()), std::make_move_iterator(bufs.end()));
        return do_put(std::move(p));
    }

    ssize_t pull(void* dst, size_t len) {
        if (eof()) {
            return 0;
        }
        // If we have data in buffers, we can complete.
        // Otherwise, we must be conservative.
        if (_input.empty()) {
            gnutls_transport_set_errno(*this, EAGAIN);
            return -1;
        }
        auto n = std::min(len, _input.size());
        memcpy(dst, _input.get(), n);
        _input.trim_front(n);
        return n;
    }
    ssize_t vec_push(const giovec_t * iov, int iovcnt) {
        if (!_output_pending.available()) {
            gnutls_transport_set_errno(*this, EAGAIN);
            return -1;
        }
        try {
            ssize_t n; // Set on the good path and unused on the bad path

            if (!_output_pending.failed()) {
                std::vector<temporary_buffer<char>> msg;
                msg.reserve(iovcnt);
                n = 0;
                for (int i = 0; i < iovcnt; ++i) {
                    msg.emplace_back(reinterpret_cast<const char*>(iov[i].iov_base), iov[i].iov_len);
                    n += iov[i].iov_len;
                }
                _output_pending = _out.put(std::move(msg));
            }
            if (_output_pending.failed()) {
                // exception is copied back into _output_pending
                // by the catch handlers below
                std::rethrow_exception(_output_pending.get_exception());
            }
            return n;
        } catch (const std::system_error& e) {
            gnutls_transport_set_errno(*this, e.code().value());
            _output_pending = make_exception_future<>(std::current_exception());
        } catch (...) {
            gnutls_transport_set_errno(*this, EIO);
            _output_pending = make_exception_future<>(std::current_exception());
        }
        return -1;
    }

    operator gnutls_session_t() const {
        return _session.get();
    }

    future<>
    handle_error(int res) {
        _error = std::make_exception_ptr(std::system_error(res, local_error_category()));
        return make_exception_future(_error);
    }
    future<>
    handle_output_error(int res) {
        _error = std::make_exception_ptr(std::system_error(res, local_error_category()));
        // #453
        // defensively wait for output before generating the error.
        // if we have both error code and an exception in output
        // future, throw both.
        return wait_for_output().then_wrapped([this, res](auto f) {
            try {
                f.get();
                // output was ok/done, just generate error code exception
                return make_exception_future(_error);
            } catch (...) {
                std::throw_with_nested(std::system_error(res, local_error_category()));
            }
        });
    }
    future<> do_shutdown() {
        if (_error || !_connected) {
            return make_ready_future();
        }
        auto res = gnutls_bye(*this, GNUTLS_SHUT_WR);
        if (res < 0) {
            switch (res) {
            case GNUTLS_E_AGAIN:
                // We only send "bye" alert, letting a "normal" (either pending, or subsequent)
                // read deal with reading the expected EOF alert.
                SEASTAR_ASSERT(gnutls_record_get_direction(*this) == 1);
                return wait_for_output().then([this] {
                    return do_shutdown();
                });
            default:
                return handle_output_error(res);
            }
        }
        return wait_for_output();
    }
    future<> wait_for_eof() {
        // read records until we get an eof alert
        // since this call could time out, we must not ac
        return with_semaphore(_in_sem, 1, [this] {
            if (_error || !_connected) {
                return make_ready_future();
            }
            if (!_options.wait_for_data_on_shutdown) {
                if (eof()) {
                    return make_ready_future<>();
                }
                return do_get().discard_result();
            }

            return repeat([this] {
                if (eof()) {
                    return make_ready_future<stop_iteration>(stop_iteration::yes);
                }
                return do_get().then([](auto buf) {
                   return make_ready_future<stop_iteration>(stop_iteration::no);
                });
            });
        });
    }
    future<> shutdown() {
        // first, make sure any pending write is done.
        // bye handshake is a flush operation, but this
        // allows us to not pay extra attention to output state
        //
        // we only send a simple "bye" alert packet. Then we
        // read from input until we see EOF. Any other reader
        // before us will get it instead of us, and mark _eof = true
        // in which case we will be no-op.
        return with_semaphore(_out_sem, 1,
                        std::bind(&session::do_shutdown, this)).then(
                        std::bind(&session::wait_for_eof, this)).finally([me = shared_from_this()] {});
        // note moved finally clause above. It is theorethically possible
        // that we could complete do_shutdown just before the close calls
        // below, get pre-empted, have "close()" finish, get freed, and
        // then call wait_for_eof on stale pointer.
    }
    void close() noexcept override {
        // only do once.
        if (!std::exchange(_shutdown, true)) {
            auto me = shared_from_this();
            auto f = _options.bye_timeout.count() > 0 && (_options.wait_for_eof_on_shutdown._value == true)
                // try to bye-handshake us nicely, but after a timeout we forcefully close.
                ? with_timeout(timer<>::clock::now() + _options.bye_timeout, shutdown())
                : make_ready_future<>();
            engine().run_in_background(std::move(f).finally([this] {
                _eof = true;
                try {
                    (void)_in.close().handle_exception([](std::exception_ptr) {}); // should wake any waiters
                } catch (...) {
                }
                try {
                    (void)_out.close().handle_exception([](std::exception_ptr) {});
                } catch (...) {
                }
                // make sure to wait for handshake attempt to leave semaphores. Must be in same order as
                // handshake aqcuire, because in worst case, we get here while a reader is attempting
                // re-handshake.
                return with_semaphore(_in_sem, 1, [this] {
                    return with_semaphore(_out_sem, 1, [] {});
                });
            }).then_wrapped([me = std::move(me)](future<> f) { // must keep object alive until here.
                f.ignore_ready_future();
            }));
        }
    }
    // helper for sink
    future<> flush() noexcept override {
        return with_semaphore(_out_sem, 1, [this] {
            return _out.flush();
        });
    }

    seastar::net::connected_socket_impl& socket() const override {
        return *_sock;
    }

    // helper routine.
    template<typename Func, typename... Args>
    auto state_checked_access(Func&& f, Args&& ...args) {
        using future_type = typename futurize<std::invoke_result_t<Func, Args...>>::type;
        using result_t = typename future_type::value_type;
        if (_error) {
            return make_exception_future<result_t>(_error);
        }
        if (_shutdown) {
            return make_exception_future<result_t>(std::system_error(ENOTCONN, std::system_category()));
        }
        if (!_connected) {
            return handshake().then([this, f = std::move(f), ...args = std::forward<Args>(args)]() mutable {
                // always recurse, in case malicious api caller does a shutdown while the above handshake is
                // happening. I.e. misuses the api.
                return session::state_checked_access(std::move(f), std::forward<Args>(args)...);
            });
        }
        return futurize_invoke(f, std::forward<Args>(args)...);
    }

    future<bool> is_resumed() override {
        return state_checked_access([this] {
            return gnutls_session_is_resumed(*this) != 0;
        });
    }
    future<session_data> get_session_resume_data() override {
        return state_checked_access([this] {
            /**
             * Session ticket data is not available just because handshake
             * was done. First off, of course other part must support it,
             * but we also (mostly?) need to actually transfer data before
             * the ticket is received.
             *
             * Check session flags so we can return no data in the case
             * none is avail. Gnutls returns a 4-byte "empty marker"
             * on none avail.
            */
            auto flags = gnutls_session_get_flags(*this);
            if ((flags & GNUTLS_SFLAGS_SESSION_TICKET) == 0) {
                return session_data{};
            }
            gnutls_datum tmp;
            gtls_chk(gnutls_session_get_data2(*this, &tmp));
            return session_data(tmp.data, tmp.data + tmp.size);
        });
    }
    future<std::optional<session_dn>> get_distinguished_name() override {
        return state_checked_access([this] {
            return extract_dn_information();
        });
    }
    future<std::vector<subject_alt_name>> get_alt_name_information(std::unordered_set<subject_alt_name_type> types) override {
        return state_checked_access([this](std::unordered_set<subject_alt_name_type> types) {
            std::vector<subject_alt_name> res;

            auto peer = get_peer_certificate();
            if (!peer) {
                return res;
            }

        	for (auto i = 0u; ; i++) {
                size_t size = 0;

                auto err = gnutls_x509_crt_get_subject_alt_name(peer.get(), i, nullptr, &size, nullptr);

                if (err == GNUTLS_E_REQUESTED_DATA_NOT_AVAILABLE) {
                    break;
                }
                if (err != GNUTLS_E_SHORT_MEMORY_BUFFER) {
                    gtls_chk(err); // will throw
                }
                sstring buf;
                buf.resize(size);

                err = gnutls_x509_crt_get_subject_alt_name(peer.get(), i, buf.data(), &size, nullptr);
                if (err < 0) {
                    gtls_chk(err); // will throw
                }

                static_assert(int(subject_alt_name_type::dnsname) == GNUTLS_SAN_DNSNAME);
                static_assert(int(subject_alt_name_type::rfc822name) == GNUTLS_SAN_RFC822NAME);
                static_assert(int(subject_alt_name_type::uri) == GNUTLS_SAN_URI);
                static_assert(int(subject_alt_name_type::ipaddress) == GNUTLS_SAN_IPADDRESS);
                static_assert(int(subject_alt_name_type::othername) == GNUTLS_SAN_OTHERNAME);
                static_assert(int(subject_alt_name_type::dn) == GNUTLS_SAN_DN);

                subject_alt_name v;

                v.type = subject_alt_name_type(err);

                if (!types.empty() && !types.count(v.type)) {
                    continue;
                }

                switch (v.type) {
                    case subject_alt_name_type::ipaddress:
                    {
                        if (size == sizeof(::in_addr)) {
                            ::in_addr addr;
                            memcpy(&addr, buf.data(), size);
                            v.value = net::inet_address(addr);
                        } else if (size == sizeof(::in6_addr)) {
                            ::in6_addr addr;
                            memcpy(&addr, buf.data(), size);
                            v.value = net::inet_address(addr);
                        } else {
                            throw std::runtime_error(fmt::format("Unexpected size {} for ipaddress alt name value", size));
                        }
                        break;
                    }
                    default:
                        // data we get back is null-terminated.
                        while (!buf.empty() && buf.back() == 0) {
                            buf.resize(buf.size() - 1);
                        }
                        v.value = std::move(buf);
                        break;
                }

                res.emplace_back(std::move(v));
        	}
            return res;
        }, std::move(types));
    }

    future<std::vector<certificate_data>> get_peer_certificate_chain() override {
        return state_checked_access([this] {
            unsigned int list_size = 0;
            const gnutls_datum_t* client_cert_list = gnutls_certificate_get_peers(*this, &list_size);
            auto res = std::vector<certificate_data>{};
            res.reserve(list_size);
            if (client_cert_list) {
                for (auto const& client_cert : std::span{client_cert_list, list_size}) {
                    res.emplace_back(client_cert.size);
                    std::copy_n(client_cert.data, client_cert.size, res.back().data());
                }
            }
            return res;
        });
    }

    future<std::optional<sstring>> get_selected_alpn_protocol() override {
        return state_checked_access([this]() -> std::optional<sstring> {
            gnutls_datum_t selected_proto_datum = { nullptr, 0 };
            int rv = gnutls_alpn_get_selected_protocol(*this, &selected_proto_datum);
            if (rv != 0) {
                return std::nullopt;
            }
            return {{reinterpret_cast<const char*>(selected_proto_datum.data), selected_proto_datum.size}};
        });
    }

    future<sstring> get_cipher_suite() override {
        return state_checked_access([this] {
            return sstring(gnutls_ciphersuite_get(*this));
        });
    }

    future<sstring> get_protocol_version() override {
        return state_checked_access([this]() {
            return sstring(gnutls_protocol_get_name(gnutls_protocol_get_version(*this)));
        });
    }

private:

    using x509_ctr_ptr = std::unique_ptr<gnutls_x509_crt_int, void (*)(gnutls_x509_crt_t)>;

    x509_ctr_ptr get_peer_certificate() const {
        unsigned int list_size = 0;
        const gnutls_datum_t* client_cert_list = gnutls_certificate_get_peers(*this, &list_size);
        if (client_cert_list && list_size > 0) {
            gnutls_x509_crt_t peer_leaf_cert = nullptr;
            gtls_chk(gnutls_x509_crt_init(&peer_leaf_cert));

            x509_ctr_ptr res(peer_leaf_cert, &gnutls_x509_crt_deinit);
            gtls_chk(gnutls_x509_crt_import(peer_leaf_cert, &(client_cert_list[0]), GNUTLS_X509_FMT_DER));
            return res;
        }
        return x509_ctr_ptr(nullptr, &gnutls_x509_crt_deinit);
    }

    std::optional<session_dn> extract_dn_information() const {
        auto peer_leaf_cert = get_peer_certificate();
        if (!peer_leaf_cert) {
            return std::nullopt;
        }
        auto [ec, subject] = get_gtls_string(gnutls_x509_crt_get_dn, peer_leaf_cert.get());
        auto [ec2, issuer] = get_gtls_string(gnutls_x509_crt_get_issuer_dn, peer_leaf_cert.get());
        if (ec || ec2) {
            throw std::runtime_error("error while extracting certificate DN strings");
        }
        return session_dn{.subject=subject, .issuer=issuer};
    }

    type _type;

    std::unique_ptr<net::connected_socket_impl> _sock;
    shared_ptr<gnutls_provider_certificate_credentials_impl> _creds;
    data_source _in;
    data_sink _out;

    semaphore _in_sem, _out_sem;

    tls_options _options;

    bool _eof = false;
    bool _shutdown = false;
    bool _connected = false;
    std::exception_ptr _error;

    future<> _output_pending;
    buf_type _input;

    // modify this to a unique_ptr to handle exceptions in our constructor.
    std::unique_ptr<std::remove_pointer_t<gnutls_session_t>, void(*)(gnutls_session_t)> _session;
};


}




shared_ptr<tls::session_impl> tls::gnutls::make_session(
        tls::session_type type,
        shared_ptr<tls::certificate_credentials> creds,
        std::unique_ptr<net::connected_socket_impl> sock,
        const tls::tls_options& options) {
    auto t = type == tls::session_type::CLIENT ? session::type::CLIENT : session::type::SERVER;
    return seastar::make_shared<session>(t, std::move(creds), std::move(sock), options);
}

const std::error_category& tls::gnutls::error_category() {
    static const gnutls_error_category ec;
    return ec;
}

std::vector<uint8_t> tls::gnutls::generate_session_ticket_key() {
    gnutls_datum_t key;
    gtls_chk(gnutls_session_ticket_key_generate(&key));
    auto result = std::vector<uint8_t>(key.data, key.data + key.size);
    gnutls_free(key.data);
    return result;
}

shared_ptr<tls::credentials_impl> tls::gnutls::make_credentials_impl() {
    return make_shared<gnutls_provider_certificate_credentials_impl>();
}

std::unique_ptr<tls::dh_params_impl> tls::gnutls::make_dh_params(tls::dh_params::level lvl) {
    return std::make_unique<gnutls_provider_dh_params_impl>(lvl);
}

std::unique_ptr<tls::dh_params_impl> tls::gnutls::make_dh_params(const tls::blob& b, tls::x509_crt_format fmt) {
    return std::make_unique<gnutls_provider_dh_params_impl>(b, fmt);
}

void tls::gnutls::init_error_codes() {
    tls::ERROR_UNKNOWN_COMPRESSION_ALGORITHM = GNUTLS_E_UNKNOWN_COMPRESSION_ALGORITHM;
    tls::ERROR_UNKNOWN_CIPHER_TYPE = GNUTLS_E_UNKNOWN_CIPHER_TYPE;
    tls::ERROR_INVALID_SESSION = GNUTLS_E_INVALID_SESSION;
    tls::ERROR_UNEXPECTED_HANDSHAKE_PACKET = GNUTLS_E_UNEXPECTED_HANDSHAKE_PACKET;
    tls::ERROR_UNKNOWN_CIPHER_SUITE = GNUTLS_E_UNKNOWN_CIPHER_SUITE;
    tls::ERROR_UNKNOWN_ALGORITHM = GNUTLS_E_UNKNOWN_ALGORITHM;
    tls::ERROR_UNSUPPORTED_SIGNATURE_ALGORITHM = GNUTLS_E_UNSUPPORTED_SIGNATURE_ALGORITHM;
    tls::ERROR_SAFE_RENEGOTIATION_FAILED = GNUTLS_E_SAFE_RENEGOTIATION_FAILED;
    tls::ERROR_UNSAFE_RENEGOTIATION_DENIED = GNUTLS_E_UNSAFE_RENEGOTIATION_DENIED;
    tls::ERROR_UNKNOWN_SRP_USERNAME = GNUTLS_E_UNKNOWN_SRP_USERNAME;
    tls::ERROR_PREMATURE_TERMINATION = GNUTLS_E_PREMATURE_TERMINATION;
    tls::ERROR_PUSH = GNUTLS_E_PUSH_ERROR;
    tls::ERROR_PULL = GNUTLS_E_PULL_ERROR;
    tls::ERROR_UNEXPECTED_PACKET = GNUTLS_E_UNEXPECTED_PACKET;
    tls::ERROR_UNSUPPORTED_VERSION = GNUTLS_E_UNSUPPORTED_VERSION_PACKET;
    tls::ERROR_NO_CIPHER_SUITES = GNUTLS_E_NO_CIPHER_SUITES;
    tls::ERROR_DECRYPTION_FAILED = GNUTLS_E_DECRYPTION_FAILED;
    tls::ERROR_MAC_VERIFY_FAILED = GNUTLS_E_MAC_VERIFY_FAILED;
}

} // namespace seastar
