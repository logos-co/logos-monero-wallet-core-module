#include "wallet_runtime.h"

#include <cctype>
#include <cerrno>
#include <set>
#include "address_check.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <random>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <vector>
#else
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

extern "C" {
#include "monero_wallet2_api_c.h"
}

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

// monero_c is NOT uniform about who owns a returned const char*, and the header documents
// nothing. Most getters hand back a malloc'd copy the caller must release; a few return an
// interior pointer into engine-owned storage, and calling free() on one of those is an invalid
// free that ABORTS the process — which is exactly what killed this module mid-broadcast
// (___BUG_IN_CLIENT_OF_LIBMALLOC_POINTER_BEING_FREED_WAS_NOT_ALLOCATED, in take(), from
// doCommit, AFTER the transaction had already been relayed).
//
// So ownership is explicit at the call site: take() for the ones proven to be owned copies,
// borrow() for the ones proven not to be. tools/probe_ownership.cpp reproduces that proof
// against whichever build of the library is in use; run it before adding a call here.

// Owned by us: copy, then release.
std::string take(const char* p) {
    std::string s = p ? p : "";
    if (p) MONERO_free(const_cast<char*>(p));
    return s;
}

// A Monero transaction hash is 32 bytes as 64 hex characters. txid() may hand back several,
// joined by the separator. Anything else — empty, truncated, garbage from a pointer whose
// storage has already gone — is not shown to the user as a transaction id.
bool looksLikeTxid(const std::string& joined) {
    if (joined.empty()) return false;
    size_t start = 0;
    while (start <= joined.size()) {
        const size_t comma = joined.find(',', start);
        const std::string one = joined.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        if (one.size() != 64) return false;
        for (char c : one) if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return true;
}

// The separator-joining getters (monero_c's vectorToString family: PendingTransaction_txid,
// TransactionInfo_subaddrIndex, ...) are owned by the CALLER when they produce something and
// return a shared read-only literal when the list is empty. Freeing the literal is an invalid
// free and aborts the process; not freeing the buffer leaks one allocation per call.
//
// Measured on a real funded transaction against 0.18.4.6-RC2:
//   txid BEFORE commit -> "fdc46c0a…b917" (64 hex), FREEABLE
//   txid AFTER  commit -> ""             , ABORTS on free
// So the rule is the emptiness, not the function.
std::string takeJoined(const char* p) {
    std::string s = p ? p : "";
    if (p && *p) MONERO_free(const_cast<char*>(p));
    return s;
}

// A read never waits longer than this for the wallet. A build fetches decoys for ~15 s holding
// the wallet exclusively, and the IPC deadline is 20 s: blocking a status poll behind it would
// turn a busy wallet into a dead one. Reporting "busy" keeps the surface honest and responsive.
constexpr std::chrono::milliseconds kReadWait{750};

int nettypeOf(const std::string& network) {
    if (network == "testnet") return 1;
    if (network == "stagenet") return 2;
    return 0;   // mainnet, and regtest (a fakechain uses mainnet address rules)
}

bool isLoopback(const std::string& url) {
    return url.find("127.0.0.1") != std::string::npos || url.find("localhost") != std::string::npos
        || url.find("[::1]") != std::string::npos;
}

// wallet2 wants host:port for its SOCKS proxy; the node module stores a URL.
std::string proxyHostPort(std::string p) {
    const auto at = p.find("://");
    if (at != std::string::npos) p = p.substr(at + 3);
    while (!p.empty() && p.back() == '/') p.pop_back();
    return p;
}

std::string hostPort(std::string url) {
    const auto at = url.find("://");
    if (at != std::string::npos) url = url.substr(at + 3);
    while (!url.empty() && url.back() == '/') url.pop_back();
    return url;
}

std::string randomToken() {
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    char buf[33];
    for (int i = 0; i < 32; ++i) buf[i] = "0123456789abcdef"[rng() & 15];
    buf[32] = 0;
    return buf;
}

bool parseAtomic(const std::string& s, uint64_t& out) {
    if (s.empty() || s.find_first_not_of("0123456789") != std::string::npos) return false;
    errno = 0;
    out = std::strtoull(s.c_str(), nullptr, 10);
    return errno == 0;
}

json err(const std::string& msg) { return json{{"ok", false}, {"error", msg}}; }

// A JSON null reads as empty: the node module may send one.
std::string str(const json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

// The send gate's answer while a Tor route is not on Tor yet. The prefix is the code.
const char* const kWaitingForTor =
    "waiting_for_tor: sends go only over Tor, once the wallet has caught up and moved to it";
// The same code for a send through a public node while the node module has no SOCKS port for it.
const char* const kSendWaitsForTor =
    "waiting_for_tor: sends go to a public node over Tor, once Tor is ready";

// Not an address: wallet2 then dials through a connector that always fails (net/http.cpp).
const char* const kNoRoute = "nowhere";

// identifying: a catch-up node that sends no new block for this long gives way to Tor for the
// catch-up too, whether it never answers or takes longer than this over one batch.
constexpr std::chrono::seconds kCatchUpGiveUp{90};

constexpr std::chrono::seconds kProbeEvery{3};

// On Tor the node module is asked again this often: it re-picks a seeded onion that stopped answering.
constexpr std::chrono::seconds kTorAskEvery{60};

#ifdef _WIN32
// This process's sockets connected to host:port, shut when `drop`. wallet2 cannot abandon a
// request, and a node that trickles its batch keeps every read inside the timeout; wallet2 takes
// the drop as a network error.
int socketsTo(const std::string& hostport, bool drop) {
    static const bool wsaReady = [] {
        WSADATA wsa{};
        return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    }();
    if (!wsaReady) return 0;

    const auto colon = hostport.rfind(':');
    if (colon == std::string::npos) return 0;
    std::string host = hostport.substr(0, colon);
    if (host.size() > 1 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* found = nullptr;
    if (getaddrinfo(host.c_str(), hostport.substr(colon + 1).c_str(), &hints, &found) != 0) return 0;

    int n = 0;
    const DWORD pid = GetCurrentProcessId();

    auto fetchTable = [&](ULONG family, std::vector<BYTE>& buf) -> bool {
        ULONG size = 0;
        DWORD rc = GetExtendedTcpTable(nullptr, &size, FALSE, family, TCP_TABLE_OWNER_PID_CONNECTIONS, 0);
        for (int attempt = 0; rc == ERROR_INSUFFICIENT_BUFFER && size > 0 && attempt < 3; ++attempt) {
            buf.resize(size);
            rc = GetExtendedTcpTable(buf.data(), &size, FALSE, family, TCP_TABLE_OWNER_PID_CONNECTIONS, 0);
        }
        return rc == NO_ERROR && !buf.empty();
    };

    std::vector<BYTE> buf;
    if (fetchTable(AF_INET, buf)) {
        const auto* tbl = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buf.data());
        for (DWORD i = 0; i < tbl->dwNumEntries; ++i) {
            const auto& row = tbl->table[i];
            if (row.dwOwningPid != pid || row.dwState != MIB_TCP_STATE_ESTAB) continue;
            const uint16_t port = static_cast<uint16_t>(row.dwRemotePort);
            for (const addrinfo* a = found; a; a = a->ai_next) {
                if (a->ai_family != AF_INET) continue;
                const auto* q = reinterpret_cast<const sockaddr_in*>(a->ai_addr);
                if (port == q->sin_port && row.dwRemoteAddr == q->sin_addr.s_addr) {
                    if (drop) {
                        MIB_TCPROW del{};
                        del.dwState = MIB_TCP_STATE_DELETE_TCB;
                        del.dwLocalAddr = row.dwLocalAddr;
                        del.dwLocalPort = row.dwLocalPort;
                        del.dwRemoteAddr = row.dwRemoteAddr;
                        del.dwRemotePort = row.dwRemotePort;
                        SetTcpEntry(&del);
                    }
                    ++n;
                    break;
                }
            }
        }
    }

    if (fetchTable(AF_INET6, buf)) {
        const auto* tbl = reinterpret_cast<const MIB_TCP6TABLE_OWNER_PID*>(buf.data());
        for (DWORD i = 0; i < tbl->dwNumEntries; ++i) {
            const auto& row = tbl->table[i];
            if (row.dwOwningPid != pid || row.dwState != MIB_TCP_STATE_ESTAB) continue;
            const uint16_t port = static_cast<uint16_t>(row.dwRemotePort);
            for (const addrinfo* a = found; a; a = a->ai_next) {
                if (a->ai_family != AF_INET6) continue;
                const auto* q = reinterpret_cast<const sockaddr_in6*>(a->ai_addr);
                if (port == q->sin6_port && std::memcmp(row.ucRemoteAddr, &q->sin6_addr, sizeof q->sin6_addr) == 0) {
                    ++n;
                    break;
                }
            }
        }
    }

    freeaddrinfo(found);
    return n;
}
#else
bool samePeer(const sockaddr_storage& peer, const sockaddr* a) {
    if (peer.ss_family != a->sa_family) return false;
    if (a->sa_family == AF_INET) {
        const auto& p = reinterpret_cast<const sockaddr_in&>(peer);
        const auto* q = reinterpret_cast<const sockaddr_in*>(a);
        return p.sin_port == q->sin_port && p.sin_addr.s_addr == q->sin_addr.s_addr;
    }
    if (a->sa_family == AF_INET6) {
        const auto& p = reinterpret_cast<const sockaddr_in6&>(peer);
        const auto* q = reinterpret_cast<const sockaddr_in6*>(a);
        return p.sin6_port == q->sin6_port && std::memcmp(&p.sin6_addr, &q->sin6_addr, sizeof q->sin6_addr) == 0;
    }
    return false;
}

// This process's sockets connected to host:port, shut when `drop`. wallet2 cannot abandon a
// request, and a node that trickles its batch keeps every read inside the timeout; wallet2 takes
// the drop as a network error.
int socketsTo(const std::string& hostport, bool drop) {
    const auto colon = hostport.rfind(':');
    if (colon == std::string::npos) return 0;
    std::string host = hostport.substr(0, colon);
    if (host.size() > 1 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* found = nullptr;
    if (getaddrinfo(host.c_str(), hostport.substr(colon + 1).c_str(), &hints, &found) != 0) return 0;
    int n = 0;
    const long maxFd = std::min<long>(sysconf(_SC_OPEN_MAX), 4096);
    for (int fd = 0; fd < maxFd; ++fd) {
        sockaddr_storage peer{};
        socklen_t len = sizeof peer;
        if (getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &len) != 0) continue;
        for (const addrinfo* a = found; a; a = a->ai_next)
            if (samePeer(peer, a->ai_addr)) { if (drop) ::shutdown(fd, SHUT_RDWR); ++n; break; }
    }
    freeaddrinfo(found);
    return n;
}
#endif

} // namespace

const char* WalletRuntime::stateName(State s) {
    switch (s) {
        case State::NoWallet: return "no_wallet";
        case State::Opening:  return "opening";
        case State::Syncing:  return "syncing";
        case State::Ready:    return "ready";
        case State::Closing:  return "closing";
        case State::Failed:   return "failed";
    }
    return "unknown";
}

const char* WalletRuntime::routeName(Route r) {
    switch (r) {
        case Route::Direct:        return "direct";
        case Route::CatchUp:       return "catch_up";
        case Route::WaitingForTor: return "waiting_for_tor";
        case Route::Tor:           return "tor";
    }
    return "unknown";
}

WalletRuntime::WalletRuntime(EmitFn emit, NodeResolver resolve, OpenNotifier notify)
    : m_emit(std::move(emit)), m_resolve(std::move(resolve)), m_notify(std::move(notify)) {
    MONERO_WalletManagerFactory_setLogLevel(0);
    m_wm = MONERO_WalletManagerFactory_getWalletManager();
    m_thread = std::thread([this] { threadMain(); });
    m_probeThread = std::thread([this] { probeMain(); });
}

WalletRuntime::~WalletRuntime() { shutdown(); }

void WalletRuntime::setWalletsDir(const std::string& dir) {
    std::lock_guard<std::mutex> g(m_stateMu);
    m_walletsDir = dir;
}

std::string WalletRuntime::walletPath(const std::string& name) const {
    return (fs::path(m_walletsDir) / name).string();
}

// ── Tickets ──────────────────────────────────────────────────────────────

json WalletRuntime::startJob(const std::string& kind, const json& params) {
    static const char* kinds[] = {"open_wallet", "create_wallet", "restore_from_seed", "restore_from_keys",
                                  "close_wallet", "rescan", "create_transaction", "commit_transaction",
                                  "dispose_transaction", "change_password"};
    bool known = false;
    for (auto k : kinds) known |= (kind == k);
    if (!known) return err("unknown job kind: " + kind);
    if (m_walletsDir.empty()) return err("module context not ready (no wallets directory)");

    auto job = std::make_shared<Job>();
    job->kind = kind;
    job->params = params.is_object() ? params : json::object();
    job->receipt = randomToken();
    {
        std::lock_guard<std::mutex> g(m_qmu);
        job->id = "j" + std::to_string(m_nextId++);
        m_jobs[job->id] = job;
        m_queue.push_back(job);
    }
    m_cv.notify_one();
    return json{{"ok", true}, {"jobId", job->id}, {"receipt", job->receipt}};
}

json WalletRuntime::jobStatus(const std::string& id, const std::string& receipt) {
    std::lock_guard<std::mutex> g(m_qmu);
    auto it = m_jobs.find(id);
    if (it == m_jobs.end() || it->second->receipt != receipt) return err("unknown job");
    const auto& j = *it->second;
    return json{{"ok", true}, {"state", j.state}, {"progress", j.progress}, {"error", j.error}};
}

json WalletRuntime::jobResult(const std::string& id, const std::string& receipt) {
    std::lock_guard<std::mutex> g(m_qmu);
    auto it = m_jobs.find(id);
    if (it == m_jobs.end() || it->second->receipt != receipt) return err("unknown job");
    auto& j = *it->second;
    if (j.acked) return err("job already acked");
    if (j.state == "failed") return err(j.error);
    if (j.state != "done") return err("job not finished: " + j.state);
    return json{{"ok", true}, {"result", j.result}};
}

bool WalletRuntime::ackJob(const std::string& id, const std::string& receipt) {
    std::lock_guard<std::mutex> g(m_qmu);
    auto it = m_jobs.find(id);
    if (it == m_jobs.end() || it->second->receipt != receipt) return false;
    if (it->second->state != "done" && it->second->state != "failed") return false;
    m_jobs.erase(it);
    return true;
}

bool WalletRuntime::cancelJob(const std::string& id, const std::string& receipt) {
    std::lock_guard<std::mutex> g(m_qmu);
    auto it = m_jobs.find(id);
    if (it == m_jobs.end() || it->second->receipt != receipt) return false;
    if (it->second->state != "queued") return false;
    for (auto q = m_queue.begin(); q != m_queue.end(); ++q) {
        if ((*q)->id == id) { m_queue.erase(q); break; }
    }
    m_jobs.erase(it);
    return true;
}

// ── Worker ───────────────────────────────────────────────────────────────

void WalletRuntime::threadMain() {
    for (;;) {
        std::shared_ptr<Job> job;
        {
            std::unique_lock<std::mutex> lk(m_qmu);
            m_cv.wait_for(lk, std::chrono::seconds(2), [this] { return m_stop || !m_queue.empty(); });
            if (m_stop) return;
            if (!m_queue.empty()) { job = m_queue.front(); m_queue.pop_front(); job->state = "running"; }
        }
        // tick() calls into wallet2 too, so it gets the same protection as a job.
        try {
            if (job) run(job); else tick();
        } catch (...) {
        }
    }
}

void WalletRuntime::run(const std::shared_ptr<Job>& job) {
    resetLocksOnce();
    json out;
    try {
        const auto& k = job->kind;
        if (k == "open_wallet" || k == "create_wallet" || k == "restore_from_seed" || k == "restore_from_keys")
            out = doOpenLike(job);
        else if (k == "close_wallet")        out = doClose();
        else if (k == "rescan")              out = doRescan();
        else if (k == "create_transaction")  out = doCreateTransaction(job->params);
        else if (k == "commit_transaction")  out = doCommit(job->params);
        else if (k == "dispose_transaction") out = doDispose(job->params);
        else if (k == "change_password")     out = doChangePassword(job->params);
    } catch (const std::exception& e) {
        out = err(std::string("exception: ") + e.what());
    } catch (...) {
        // Not every throw from wallet2 and its dependencies derives from std::exception, and
        // one escaping this thread takes the entire module process down with it.
        out = err("the wallet engine raised an unknown error");
    }
    std::string state;
    {
        std::lock_guard<std::mutex> g(m_qmu);
        if (out.value("ok", false)) { job->state = "done"; job->result = out.value("result", json::object()); }
        else { job->state = "failed"; job->error = out.value("error", "unknown error"); }
        state = job->state;
    }
    try {
        m_emit("jobFinished", json{{"jobId", job->id}, {"state", state}});
    } catch (...) {
        // The emit crosses IPC; a failure there must not abort a job that already settled.
    }
}

void WalletRuntime::probeMain() {
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(m_qmu);
            // No predicate: an open or a move notifies to have its reading now.
            if (!m_stop) m_probeCv.wait_for(lk, kProbeEvery);
            if (m_stop) return;
        }
        try {
            std::shared_lock<std::shared_timed_mutex> h(m_handleMu, kReadWait);
            if (!h.owns_lock() || !m_wallet) continue;
            std::string peer;
            { std::lock_guard<std::mutex> g(m_stateMu); peer = m_dialPeer; }
            // wallet2's own socket, read off this process: its connected() waits on the daemon lock.
            const bool connected = !peer.empty() && socketsTo(peer, false) > 0;
            // Catching up, wallet2 holds that lock for whole batches, and the height would wait
            // behind them holding the handle, which every job needs. Synchronized, requests are short.
            const uint64_t height = connected && MONERO_Wallet_synchronized(m_wallet)
                                  ? MONERO_Wallet_daemonBlockChainHeight(m_wallet) : 0;
            // Still under the handle: a close in between would otherwise get this wallet's reading.
            std::lock_guard<std::mutex> g(m_stateMu);
            m_probed = true;
            m_daemonConnected = connected;
            if (height) m_daemonHeight = height;
        } catch (...) {
        }
    }
}

// Idle tick: flip syncing -> ready when wallet2 reports synchronized (and back if it
// falls behind), so the state event fires without anyone polling status(). A Tor route not
// on Tor yet moves to it here: from the catch-up node once synchronized, or once Tor is ready.
void WalletRuntime::tick() {
    resetLocksOnce();
    std::shared_lock<std::shared_timed_mutex> h(m_handleMu);
    if (!m_wallet) return;
    // Neither waits on the daemon: wallet2 answers both from what it already holds.
    const bool synced = MONERO_Wallet_synchronized(m_wallet);
    const uint64_t height = MONERO_Wallet_blockChainHeight(m_wallet);
    h.unlock();
    const auto now = std::chrono::steady_clock::now();
    Route route;
    bool stuck, askTor;
    std::string network, bound;
    {
        std::lock_guard<std::mutex> g(m_stateMu);
        route = m_route;
        if (height > m_progressHeight) { m_progressHeight = height; m_progressAt = now; }
        stuck = route == Route::CatchUp && !synced && now - m_progressAt > kCatchUpGiveUp;
        askTor = route == Route::Tor && now - m_torAskedAt >= kTorAskEvery;
        if (askTor) { m_torAskedAt = now; network = m_network; bound = m_torUrl; }
    }
    if ((route == Route::CatchUp && (synced || stuck)) || route == Route::WaitingForTor) moveToTor(stuck && !synced);
    else if (askTor) {
        const json node = m_resolve(network);
        const std::string url = str(node, "url"), proxy = str(node, "proxy");
        if (!node.contains("error") && !url.empty() && url != bound && !proxy.empty() && proxy != "tor") moveToTor(false, &node);
    }
    State cur;
    { std::lock_guard<std::mutex> g(m_stateMu); cur = m_state; }
    if (cur == State::Syncing && synced) setState(State::Ready);
    else if (cur == State::Ready && !synced) setState(State::Syncing);
}

void WalletRuntime::moveToTor(bool abandon, const json* resolved) {
    std::string network;
    Route from;
    { std::lock_guard<std::mutex> g(m_stateMu); network = m_network; from = m_route; }
    const json node = resolved ? *resolved : m_resolve(network);
    const std::string url = str(node, "url"), proxy = str(node, "proxy");
    const bool ready = !node.contains("error") && !url.empty() && !proxy.empty() && proxy != "tor";

    if (!ready && from == Route::WaitingForTor) return;
    // Nothing more goes to the catch-up node: stop the refresh, then wait out the request in
    // flight going offline. Shared, so reads keep answering through that wait.
    {
        std::shared_lock<std::shared_timed_mutex> s(m_handleMu);
        if (!m_wallet) return;
        MONERO_Wallet_pauseRefresh(m_wallet);
        MONERO_Wallet_stop(m_wallet);
        if (abandon && node.contains("catchUp") && node["catchUp"].is_object())
            socketsTo(hostPort(str(node["catchUp"], "url")), true);
        MONERO_Wallet_setOffline(m_wallet, true);
        MONERO_Wallet_refresh(m_wallet);
    }
    std::unique_lock<std::shared_timed_mutex> h(m_handleMu);
    if (!m_wallet) return;
    std::string error;
    if (ready) {
        if (MONERO_Wallet_init(m_wallet, hostPort(url).c_str(), 0, "", "", false, false, proxyHostPort(proxy).c_str())) {
            m_boundDaemon = hostPort(url);
            m_boundProxy = proxyHostPort(proxy);
            MONERO_Wallet_setTrustedDaemon(m_wallet, false);
            MONERO_Wallet_setOffline(m_wallet, false);
            MONERO_Wallet_setAutoRefreshInterval(m_wallet, 2000);
            MONERO_Wallet_startRefresh(m_wallet);
            MONERO_Wallet_refreshAsync(m_wallet);
        } else {
            error = "moving to Tor failed: " + take(MONERO_Wallet_errorString(m_wallet));
        }
    }
    h.unlock();
    State cur;
    {
        std::lock_guard<std::mutex> g(m_stateMu);
        m_route = ready && error.empty() ? Route::Tor : Route::WaitingForTor;
        m_progressAt = m_torAskedAt = std::chrono::steady_clock::now();
        m_torUrl = m_route == Route::Tor ? url : "";
        m_daemonConnected = false;
        m_dialPeer = m_route == Route::Tor ? proxyHostPort(proxy) : "";
        cur = m_state;
    }
    m_probeCv.notify_all();
    setState(cur, error);
}

// Worker thread, before the first job: a wallet open when an earlier instance of this module
// stopped left its lock in the node module behind.
void WalletRuntime::resetLocksOnce() {
    if (m_locksReset || !m_notify) return;
    { std::lock_guard<std::mutex> g(m_stateMu); if (m_walletsDir.empty()) return; }
    m_locksReset = true;
    for (const char* net : {"mainnet", "stagenet", "testnet", "regtest"}) notifyOpen(net, false);
}

void WalletRuntime::notifyOpen(const std::string& network, bool open) {
    if (!m_notify) return;
    try { m_notify(network, open); } catch (...) {}
}

void WalletRuntime::setState(State s, const std::string& error) {
    json payload;
    {
        std::lock_guard<std::mutex> g(m_stateMu);
        m_state = s;
        if (!error.empty()) m_lastError = error;
        payload = statusLocked();
    }
    m_emit("walletStateChanged", payload);
}

// ── Job bodies ───────────────────────────────────────────────────────────

json WalletRuntime::doOpenLike(const std::shared_ptr<Job>& job) {
    const json& p = job->params;
    const std::string name = p.value("name", ""), password = p.value("password", ""), network = p.value("network", "");
    if (name.empty() || name.find('/') != std::string::npos || name.find("..") != std::string::npos)
        return err("bad wallet name");
    if (network != "mainnet" && network != "stagenet" && network != "testnet" && network != "regtest")
        return err("unknown network: " + network);

    // Node policy first, so a refusal costs nothing.
    const json node = m_resolve(network);
    if (node.contains("error")) return err(str(node, "error"));
    const std::string url = str(node, "url");
    const std::string proxy = str(node, "proxy");
    const bool proxyRequired = node.value("proxyRequired", false);
    const std::string torUse = str(node, "torUse");
    const std::string catchUp = node.contains("catchUp") && node["catchUp"].is_object() ? str(node["catchUp"], "url") : "";
    if (url.empty()) return err("no daemon configured for " + network);
    if (proxyRequired && proxy.empty())
        return err("proxy required for " + network + " but none configured (fail-closed: refusing to connect in the clear)");

    // identifying catches up directly first; a built-in Tor still joining (proxy "tor") is
    // waited for with nowhere to dial. Every Tor route reaches Tor in tick().
    const Route route = !catchUp.empty() ? Route::CatchUp
                      : proxy == "tor"   ? Route::WaitingForTor
                      : !proxy.empty()   ? Route::Tor
                                         : Route::Direct;
    const std::string dialUrl = route == Route::CatchUp ? catchUp : url;
    const std::string dialProxy = route == Route::Tor ? proxyHostPort(proxy) : route == Route::WaitingForTor ? kNoRoute : "";

    {
        std::unique_lock<std::shared_timed_mutex> h(m_handleMu);
        if (m_wallet) return err("a wallet is already open; close it first");
    }
    setState(State::Opening);

    const int nettype = nettypeOf(network);
    const std::string path = walletPath(name);
    MONERO_WalletManager_setDaemonAddress(m_wm, hostPort(dialUrl).c_str());

    void* w = nullptr;
    const auto& k = job->kind;
    if (k == "open_wallet") {
        if (!MONERO_WalletManager_walletExists(m_wm, path.c_str())) { setState(State::NoWallet); return err("no such wallet: " + name); }
        w = MONERO_WalletManager_openWallet(m_wm, path.c_str(), password.c_str(), nettype);
    } else if (k == "create_wallet") {
        if (MONERO_WalletManager_walletExists(m_wm, path.c_str())) { setState(State::NoWallet); return err("wallet already exists: " + name); }
        w = MONERO_WalletManager_createWallet(m_wm, path.c_str(), password.c_str(), p.value("language", "English").c_str(), nettype);
    } else if (k == "restore_from_seed") {
        if (MONERO_WalletManager_walletExists(m_wm, path.c_str())) { setState(State::NoWallet); return err("wallet already exists: " + name); }
        w = MONERO_WalletManager_recoveryWallet(m_wm, path.c_str(), password.c_str(), p.value("seed", "").c_str(), nettype,
                                                 p.value("restoreHeight", 0ULL), 1, p.value("seedOffset", "").c_str());
    } else {
        if (MONERO_WalletManager_walletExists(m_wm, path.c_str())) { setState(State::NoWallet); return err("wallet already exists: " + name); }
        w = MONERO_WalletManager_createWalletFromKeys(m_wm, path.c_str(), password.c_str(), "English", nettype,
                                                       p.value("restoreHeight", 0ULL), p.value("address", "").c_str(),
                                                       p.value("viewKey", "").c_str(), p.value("spendKey", "").c_str(), 1);
    }
    if (!w || MONERO_Wallet_status(w) != 0) {
        const std::string e = w ? take(MONERO_Wallet_errorString(w)) : take(MONERO_WalletManager_errorString(m_wm));
        if (w) MONERO_WalletManager_closeWallet(m_wm, w, false);
        setState(State::NoWallet, e.empty() ? "open failed" : e);
        return err(e.empty() ? "open failed" : e);
    }

    // Check the loaded wallet before configuring a daemon, exposing its balances, or refreshing.
    // Registry metadata is advisory; the encrypted wallet is the final network authority.
    if (MONERO_Wallet_nettype(w) != nettype) {
        MONERO_WalletManager_closeWallet(m_wm, w, false);
        const std::string e = "wallet network does not match selected " + network + "; select the wallet's network and try again";
        setState(State::NoWallet, e);
        return err(e);
    }

    // A fresh regtest wallet must not inherit the timestamp-based mainnet height estimate
    // (P0: it puts the scan start at ~3.6M on a 76-block fakechain).
    if (network == "regtest" && k != "open_wallet") MONERO_Wallet_setRefreshFromBlockHeight(w, 0);

    const bool ok = MONERO_Wallet_init(w, hostPort(dialUrl).c_str(), 0, "", "", false, false, dialProxy.c_str());
    if (!ok) {
        const std::string e = take(MONERO_Wallet_errorString(w));
        MONERO_WalletManager_closeWallet(m_wm, w, k != "open_wallet");
        setState(State::NoWallet, e);
        return err("init failed: " + e);
    }
    m_boundDaemon = hostPort(dialUrl);
    m_boundProxy = dialProxy;
    if (route == Route::WaitingForTor) MONERO_Wallet_setOffline(w, true);
    MONERO_Wallet_setTrustedDaemon(w, route == Route::Direct && node.value("trusted", false) && isLoopback(url));

    // wallet2 honours the proxy but never errors when it cannot reach the node — it just sits
    // disconnected (P0-verified). Under a REQUIRED proxy from a node module that predates
    // "Use Tor for" that is a failure; with it, joining Tor or an onion service is a state.
    if (route == Route::Tor && torUse.empty()) {
        bool connected = false;
        for (int i = 0; i < 20 && !connected; ++i) {
            connected = MONERO_Wallet_connected(w) == 1;
            if (!connected) std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        if (!connected && proxyRequired) {
            MONERO_WalletManager_closeWallet(m_wm, w, true);
            setState(State::NoWallet, "daemon unreachable through the required proxy");
            return err("daemon unreachable through the required proxy");
        }
    }

    MONERO_Wallet_setAutoRefreshInterval(w, 2000);
    if (route != Route::WaitingForTor) {
        MONERO_Wallet_startRefresh(w);
        MONERO_Wallet_refreshAsync(w);
    }

    const std::string addr = take(MONERO_Wallet_address(w, 0, 0));
    {
        std::unique_lock<std::shared_timed_mutex> h(m_handleMu);
        m_wallet = w;
    }
    {
        std::lock_guard<std::mutex> g(m_stateMu);
        m_walletName = name; m_network = network; m_primaryAddress = addr; m_nettype = nettype; m_lastError.clear();
        m_route = route; m_torUse = torUse;
        const auto send = node.find("send");
        m_sendsVia = send != node.end() && send->is_object() ? "public" : "node";
        m_sendHost = m_sendsVia == "public" ? hostPort(str(*send, "url")) : "";
        m_probed = false; m_daemonConnected = false; m_daemonHeight = 0;
        m_dialPeer = route == Route::Tor ? dialProxy : route == Route::WaitingForTor ? "" : hostPort(dialUrl);
        m_progressHeight = 0; m_progressAt = m_torAskedAt = std::chrono::steady_clock::now();
        m_torUrl = route == Route::Tor ? url : "";
    }
    m_probeCv.notify_all();
    notifyOpen(network, true);
    // Restrict the files wallet2 just wrote; it uses the default umask.
    std::error_code ec;
    for (const auto& f : {path, path + ".keys", path + ".address.txt"})
        if (fs::exists(f, ec)) fs::permissions(f, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, ec);

    setState(State::Syncing);
    return json{{"ok", true}, {"result", json{{"name", name}, {"network", network}, {"address", addr},
                                              {"watchOnly", MONERO_Wallet_watchOnly(w)}}}};
}

json WalletRuntime::doClose() {
    std::unique_lock<std::shared_timed_mutex> h(m_handleMu);
    if (!m_wallet) return err("no wallet open");
    setState(State::Closing);
    void* w = m_wallet;
    m_wallet = nullptr;
    m_pendingTx.clear();
    h.unlock();
    MONERO_Wallet_store(w, "");
    const bool ok = MONERO_WalletManager_closeWallet(m_wm, w, true);
    std::string network;
    {
        std::lock_guard<std::mutex> g(m_stateMu);
        network = m_network;
        m_walletName.clear(); m_primaryAddress.clear(); m_lastSynced = false;
        m_route = Route::Direct; m_torUse.clear(); m_sendsVia.clear(); m_sendHost.clear();
        m_probed = false; m_daemonConnected = false; m_daemonHeight = 0; m_dialPeer.clear();
    }
    notifyOpen(network, false);
    setState(State::NoWallet);
    return ok ? json{{"ok", true}, {"result", json::object()}} : err("close failed");
}

json WalletRuntime::doRescan() {
    std::unique_lock<std::shared_timed_mutex> h(m_handleMu);
    if (!m_wallet) return err("no wallet open");
    MONERO_Wallet_rescanBlockchainAsync(m_wallet);
    h.unlock();
    setState(State::Syncing);
    return json{{"ok", true}, {"result", json::object()}};
}

// wallet2 is NOT safe for concurrent use, and we run its own auto-refresh thread (2 s) so the
// balance tracks the chain without polling. Building or committing a transaction while that
// thread is inside the same wallet2 object is what monero-wallet-gui avoids by calling
// pauseRefresh() first — and what aborted this module (signal 6) mid-commit. Pause for the
// whole operation and resume no matter how we leave it.
namespace {
struct RefreshPause {
    void* w;
    explicit RefreshPause(void* wallet) : w(wallet) { if (w) MONERO_Wallet_pauseRefresh(w); }
    ~RefreshPause() { if (w) { MONERO_Wallet_startRefresh(w); } }
    RefreshPause(const RefreshPause&) = delete;
    RefreshPause& operator=(const RefreshPause&) = delete;
};

// Runs `f` on every way out of a scope, a throw included.
struct OnExit {
    std::function<void()> f;
    ~OnExit() { try { f(); } catch (...) {} }
};
}

json WalletRuntime::doCreateTransaction(const json& p) {
    std::unique_lock<std::shared_timed_mutex> h(m_handleMu);
    if (!m_wallet) return err("no wallet open");
    if (sendsWaitForTor()) return err(kWaitingForTor);
    RefreshPause pause(m_wallet);
    if (MONERO_Wallet_watchOnly(m_wallet)) return err("view-only wallet cannot spend");
    uint64_t amount = 0;
    if (!parseAtomic(p.value("amount", ""), amount) || amount == 0) return err("amount must be a positive decimal string of atomic units");
    const std::string dst = p.value("address", "");
    std::string net; { std::lock_guard<std::mutex> g(m_stateMu); net = m_network; }
    if (!monero_addr::valid(dst, net)) return err("invalid destination address for this network");
    const int priority = p.value("priority", 0);
    const uint32_t account = p.value("accountIndex", 0u);

    void* pt = MONERO_Wallet_createTransaction(m_wallet, dst.c_str(), p.value("paymentId", "").c_str(), amount,
                                               0, priority, account, "", ",");
    if (!pt) return err("createTransaction returned null");
    if (MONERO_PendingTransaction_status(pt) != 0) {
        const std::string e = take(MONERO_PendingTransaction_errorString(pt));
        return err(e.empty() ? "createTransaction failed" : e);
    }
    const std::string handle = "tx" + std::to_string(m_nextTx++);
    m_pendingTx[handle] = pt;
    return json{{"ok", true}, {"result", json{
        {"txHandle", handle},
        {"amount", std::to_string(MONERO_PendingTransaction_amount(pt))},
        {"fee", std::to_string(MONERO_PendingTransaction_fee(pt))},
        {"dust", std::to_string(MONERO_PendingTransaction_dust(pt))},
        {"txCount", MONERO_PendingTransaction_txCount(pt)},
        {"txids", takeJoined(MONERO_PendingTransaction_txid(pt, ","))},
        {"destination", dst}}}};
}

json WalletRuntime::doCommit(const json& p) {
    std::string network;
    {
        std::shared_lock<std::shared_timed_mutex> s(m_handleMu);
        if (!m_wallet) return err("no wallet open");
        std::lock_guard<std::mutex> g(m_stateMu);
        network = m_network;
    }
    // Where this send goes, asked now and outside the wallet lock. Without `send` (an older node
    // module, or "your node" chosen) it goes through the node the wallet is bound to.
    const json node = m_resolve(network);
    if (node.contains("error")) return err("cannot tell where to send: " + str(node, "error"));
    const auto send = node.find("send");
    const bool viaPublic = send != node.end() && send->is_object();
    const std::string sendUrl = viaPublic ? str(*send, "url") : "", sendProxy = viaPublic ? str(*send, "proxy") : "";
    {
        std::lock_guard<std::mutex> g(m_stateMu);
        m_sendsVia = viaPublic ? "public" : "node";
        m_sendHost = viaPublic ? hostPort(sendUrl) : "";
    }

    std::unique_lock<std::shared_timed_mutex> h(m_handleMu);
    if (!m_wallet) return err("no wallet open");
    if (sendsWaitForTor()) return err(kWaitingForTor);
    // A public node only over Tor; never the wallet's own node in its place.
    if (viaPublic && (sendProxy.empty() || sendProxy == "tor")) return err(kSendWaitsForTor);
    if (viaPublic && sendUrl.empty()) return err("the node module named no public node to send through");
    RefreshPause pause(m_wallet);
    auto it = m_pendingTx.find(p.value("txHandle", ""));
    if (it == m_pendingTx.end()) return err("unknown txHandle");
    void* pt = it->second;
    // The txid exists BEFORE the relay and is empty after it — measured, see takeJoined above.
    // Reading it here also means the reporting cannot fail once the money has moved.
    std::string txids = takeJoined(MONERO_PendingTransaction_txid(pt, ","));
    if (!looksLikeTxid(txids)) txids.clear();

    const std::string host = viaPublic ? hostPort(sendUrl) : m_boundDaemon;
    std::string error;
    const bool ok = viaPublic ? commitThrough(pt, host, proxyHostPort(sendProxy), error)
                              : MONERO_PendingTransaction_commit(pt, "", false);
    if (!ok) return err(viaPublic ? error : take(MONERO_PendingTransaction_errorString(pt)));

    m_pendingTx.erase(it);   // monero_c exposes no disposeTransaction; the handle is dropped
    MONERO_Wallet_store(m_wallet, "");
    return json{{"ok", true}, {"result", json{{"txids", txids}, {"via", viaPublic ? "public" : "node"},
                                              {"sendHost", host}}}};
}

bool WalletRuntime::commitThrough(void* pt, const std::string& daemon, const std::string& proxy, std::string& error) {
    void* w = m_wallet;
    const bool trusted = MONERO_Wallet_trustedDaemon(w), offline = MONERO_Wallet_isOffline(w);
    // Back to the bound node on every way out; offline if that fails, so nothing more goes elsewhere.
    OnExit back{[&] {
        bool bound = false;
        try {
            MONERO_Wallet_setOffline(w, true);
            MONERO_Wallet_pauseRefresh(w);   // the commit restarted it; this waits out what it woke
            MONERO_Wallet_refresh(w);
            bound = MONERO_Wallet_init(w, m_boundDaemon.c_str(), 0, "", "", false, false, m_boundProxy.c_str());
            MONERO_Wallet_setTrustedDaemon(w, trusted);
            MONERO_Wallet_setAutoRefreshInterval(w, 2000);
        } catch (...) {
        }
        MONERO_Wallet_setOffline(w, bound ? offline : true);
        if (!bound) {
            std::lock_guard<std::mutex> g(m_stateMu);
            m_lastError = "could not return to your node after a send; the wallet stays offline until reopened";
        }
    }};
    // Stop the refresh and wait out its request in flight, as moveToTor does.
    MONERO_Wallet_pauseRefresh(w);
    MONERO_Wallet_stop(w);
    MONERO_Wallet_setOffline(w, true);
    MONERO_Wallet_refresh(w);
    if (!MONERO_Wallet_init(w, daemon.c_str(), 0, "", "", false, false, proxy.c_str())) {
        const std::string why = take(MONERO_Wallet_errorString(w));
        error = "public node " + daemon + ": " + (why.empty() ? "not an address wallet2 accepts" : why);
        return false;
    }
    MONERO_Wallet_setTrustedDaemon(w, false);
    MONERO_Wallet_setOffline(w, false);
    const bool ok = MONERO_PendingTransaction_commit(pt, "", false);
    // The commit restarts the refresh on its way out: offline at once, before it asks the public node.
    MONERO_Wallet_setOffline(w, true);
    MONERO_Wallet_pauseRefresh(w);
    if (!ok) error = "public node " + daemon + ": " + take(MONERO_PendingTransaction_errorString(pt));
    return ok;
}

json WalletRuntime::doDispose(const json& p) {
    std::unique_lock<std::shared_timed_mutex> h(m_handleMu);
    auto it = m_pendingTx.find(p.value("txHandle", ""));
    if (it == m_pendingTx.end()) return err("unknown txHandle");
    m_pendingTx.erase(it);
    return json{{"ok", true}, {"result", json::object()}};
}

json WalletRuntime::doChangePassword(const json& p) {
    std::unique_lock<std::shared_timed_mutex> h(m_handleMu);
    if (!m_wallet) return err("no wallet open");
    RefreshPause pause(m_wallet);
    if (!verifyPassword(p.value("oldPassword", ""))) return err("wrong password");
    if (!MONERO_Wallet_setPassword(m_wallet, p.value("newPassword", "").c_str()))
        return err(take(MONERO_Wallet_errorString(m_wallet)));
    MONERO_Wallet_store(m_wallet, "");
    return json{{"ok", true}, {"result", json::object()}};
}

bool WalletRuntime::verifyPassword(const std::string& password) {
    std::string keys;
    { std::lock_guard<std::mutex> g(m_stateMu); keys = walletPath(m_walletName) + ".keys"; }
    return MONERO_WalletManager_verifyWalletPassword(m_wm, keys.c_str(), password.c_str(), false, 1);
}

// ── Reads ────────────────────────────────────────────────────────────────

json WalletRuntime::statusLocked() {
    json j{{"state", stateName(m_state)}, {"wallet", m_walletName}, {"network", m_network},
           {"address", m_primaryAddress}, {"lastError", m_lastError},
           {"libraryVersion", MONERO_C_VERSION},
           {"torUse", m_torUse}, {"route", routeName(m_route)}, {"onTor", m_route == Route::Tor},
           {"waitingForTor", m_route == Route::CatchUp || m_route == Route::WaitingForTor}};
    if (!m_sendsVia.empty()) j["sendsVia"] = m_sendsVia;
    if (!m_sendHost.empty()) j["sendHost"] = m_sendHost;
    return j;
}

bool WalletRuntime::sendsWaitForTor() {
    std::lock_guard<std::mutex> g(m_stateMu);
    return m_route == Route::CatchUp || m_route == Route::WaitingForTor;
}

json WalletRuntime::status() {
    json j;
    {
        std::lock_guard<std::mutex> g(m_stateMu);
        j = statusLocked();
        // The probe's reading: asking wallet2 here would wait behind a slow node's batch.
        j["connected"] = m_daemonConnected;
        if (m_probed && m_daemonHeight) j["daemonHeight"] = m_daemonHeight;
    }
    // A build holds the wallet exclusively for ~15 s. Rather than stall the caller past its
    // deadline, answer with the state we already know and say the chain figures are stale.
    std::shared_lock<std::shared_timed_mutex> h(m_handleMu, kReadWait);
    if (!h.owns_lock()) { j["busy"] = true; return j; }
    if (m_wallet) {
        j["synchronized"] = MONERO_Wallet_synchronized(m_wallet);
        j["walletHeight"] = MONERO_Wallet_blockChainHeight(m_wallet);
        j["watchOnly"]    = MONERO_Wallet_watchOnly(m_wallet);
    } else {
        j["connected"] = false; j["synchronized"] = false; j["walletHeight"] = 0; j["daemonHeight"] = 0; j["watchOnly"] = false;
    }
    return j;
}

std::string WalletRuntime::balance(uint32_t account) {
    std::shared_lock<std::shared_timed_mutex> h(m_handleMu, kReadWait);
    if (!h.owns_lock()) return {};   // busy: an empty string is "not read", never "zero"
    return m_wallet ? std::to_string(MONERO_Wallet_balance(m_wallet, account)) : "0";
}

std::string WalletRuntime::unlockedBalance(uint32_t account) {
    std::shared_lock<std::shared_timed_mutex> h(m_handleMu, kReadWait);
    if (!h.owns_lock()) return {};   // busy: an empty string is "not read", never "zero"
    return m_wallet ? std::to_string(MONERO_Wallet_unlockedBalance(m_wallet, account)) : "0";
}

std::string WalletRuntime::address(uint64_t account, uint64_t index) {
    std::shared_lock<std::shared_timed_mutex> h(m_handleMu, kReadWait);
    if (!h.owns_lock()) return {};   // busy: an empty string is "not read", never "zero"
    return m_wallet ? take(MONERO_Wallet_address(m_wallet, account, index)) : "";
}

json WalletRuntime::subaddresses(uint32_t account) {
    json out = json::array();
    std::shared_lock<std::shared_timed_mutex> h(m_handleMu, kReadWait);
    if (!h.owns_lock() || !m_wallet) return out;   // busy: none read, as address() answers ""
    const size_t n = MONERO_Wallet_numSubaddresses(m_wallet, account);
    for (size_t i = 0; i < n; ++i) {
        out.push_back(json{{"index", i},
                           {"address", take(MONERO_Wallet_address(m_wallet, account, i))},
                           {"label", take(MONERO_Wallet_getSubaddressLabel(m_wallet, account, static_cast<uint32_t>(i)))}});
    }
    return out;
}

json WalletRuntime::createSubaddress(uint32_t account, const std::string& label) {
    std::unique_lock<std::shared_timed_mutex> h(m_handleMu);
    if (!m_wallet) return err("no wallet open");
    MONERO_Wallet_addSubaddress(m_wallet, account, label.c_str());
    const size_t n = MONERO_Wallet_numSubaddresses(m_wallet, account);
    if (n == 0) return err("addSubaddress failed");
    const size_t idx = n - 1;
    MONERO_Wallet_store(m_wallet, "");
    return json{{"ok", true}, {"result", json{{"index", idx}, {"address", take(MONERO_Wallet_address(m_wallet, account, idx))}}}};
}

// Rename or clear a subaddress label. Index 0 is the account's primary address, which
// wallet2 also labels ("Primary account"), so it is editable like any other.
json WalletRuntime::setSubaddressLabel(uint32_t account, uint32_t index, const std::string& label) {
    std::unique_lock<std::shared_timed_mutex> h(m_handleMu);
    if (!m_wallet) return err("no wallet open");
    if (index >= MONERO_Wallet_numSubaddresses(m_wallet, account)) return err("no such subaddress");
    MONERO_Wallet_setSubaddressLabel(m_wallet, account, index, label.c_str());
    MONERO_Wallet_store(m_wallet, "");
    return json{{"ok", true}, {"result", json{{"index", index},
                {"label", take(MONERO_Wallet_getSubaddressLabel(m_wallet, account, index))}}}};
}

json WalletRuntime::history() {
    json out = json::array();
    std::shared_lock<std::shared_timed_mutex> h(m_handleMu);
    if (!m_wallet) return out;
    void* hist = MONERO_Wallet_history(m_wallet);
    if (!hist) return out;
    MONERO_TransactionHistory_refresh(hist);
    const int n = MONERO_TransactionHistory_count(hist);
    for (int i = 0; i < n; ++i) {
        void* t = MONERO_TransactionHistory_transaction(hist, i);
        if (!t) continue;
        // Where an outgoing payment went. wallet2 records destinations only for transfers this
        // wallet made, so an incoming row carries none — the UI must not present that as "unknown".
        json dests = json::array();
        const int dn = MONERO_TransactionInfo_transfers_count(t);
        for (int d = 0; d < dn; ++d) {
            dests.push_back(json{{"address", take(MONERO_TransactionInfo_transfers_address(t, d))},
                                 {"amount", std::to_string(MONERO_TransactionInfo_transfers_amount(t, d))}});
        }
        out.push_back(json{
            {"txid", take(MONERO_TransactionInfo_hash(t))},
            {"direction", MONERO_TransactionInfo_direction(t) == 0 ? "in" : "out"},
            {"amount", std::to_string(MONERO_TransactionInfo_amount(t))},
            {"fee", std::to_string(MONERO_TransactionInfo_fee(t))},
            {"height", MONERO_TransactionInfo_blockHeight(t)},
            {"confirmations", MONERO_TransactionInfo_confirmations(t)},
            {"timestamp", MONERO_TransactionInfo_timestamp(t)},
            {"pending", MONERO_TransactionInfo_isPending(t)},
            {"failed", MONERO_TransactionInfo_isFailed(t)},
            {"coinbase", MONERO_TransactionInfo_isCoinbase(t)},
            {"unlockTime", MONERO_TransactionInfo_unlockTime(t)},
            {"paymentId", take(MONERO_TransactionInfo_paymentId(t))},
            {"description", take(MONERO_TransactionInfo_description(t))},
            {"subaddrIndex", takeJoined(MONERO_TransactionInfo_subaddrIndex(t, ","))},
            {"destinations", dests},
            {"account", MONERO_TransactionInfo_subaddrAccount(t)}});
    }
    return out;
}

bool WalletRuntime::addressValid(const std::string& addr, const std::string& network) {
    return monero_addr::valid(addr, network);
}

json WalletRuntime::revealSeed(const std::string& password) {
    std::shared_lock<std::shared_timed_mutex> h(m_handleMu);
    if (!m_wallet) return err("no wallet open");
    if (!verifyPassword(password)) return err("wrong password");
    const std::string seed = take(MONERO_Wallet_seed(m_wallet, ""));
    if (seed.empty()) return err("this wallet has no seed (restored from keys?)");
    return json{{"ok", true}, {"result", json{{"seed", seed}}}};
}

json WalletRuntime::revealViewKey(const std::string& password) {
    std::shared_lock<std::shared_timed_mutex> h(m_handleMu);
    if (!m_wallet) return err("no wallet open");
    if (!verifyPassword(password)) return err("wrong password");
    return json{{"ok", true}, {"result", json{{"viewKey", take(MONERO_Wallet_secretViewKey(m_wallet))},
                                              {"address", take(MONERO_Wallet_address(m_wallet, 0, 0))}}}};
}

json WalletRuntime::listWallets() {
    json out = json::array();
    std::string dir;
    { std::lock_guard<std::mutex> g(m_stateMu); dir = m_walletsDir; }
    std::error_code ec;
    if (dir.empty() || !fs::is_directory(dir, ec)) return out;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const std::string fn = e.path().filename().string();
        if (fn.size() > 5 && fn.compare(fn.size() - 5, 5, ".keys") == 0) out.push_back(fn.substr(0, fn.size() - 5));
    }
    return out;
}

bool WalletRuntime::walletExists(const std::string& name) {
    if (name.empty() || name.find('/') != std::string::npos) return false;
    return MONERO_WalletManager_walletExists(m_wm, walletPath(name).c_str());
}

// Serialised against the worker by m_qmu: a job is marked running under it, so while it is held no
// job can start on this wallet between the checks and the removal. Lock order: m_qmu, then
// m_stateMu (nothing takes them the other way round).
json WalletRuntime::deleteWallet(const std::string& name) {
    if (name.empty() || name.find('/') != std::string::npos || name.find('\\') != std::string::npos
        || name.find(':') != std::string::npos || name.find("..") != std::string::npos)
        return err("bad wallet name");
    std::lock_guard<std::mutex> q(m_qmu);
    for (const auto& [id, j] : m_jobs) {
        const auto n = j->params.is_object() ? j->params.find("name") : j->params.end();
        if ((j->state == "queued" || j->state == "running") && n != j->params.end() && n->is_string() && *n == name)
            return err("the wallet is busy: " + j->kind + " is in progress");
    }
    std::string dir;
    {
        std::lock_guard<std::mutex> g(m_stateMu);
        dir = m_walletsDir;
        // Opening is the running job above; open, syncing and closing all hold the name.
        if (m_state != State::NoWallet && m_walletName == name)
            return err("close the wallet first");
    }
    if (dir.empty()) return err("module context not ready (no wallets directory)");
    const fs::path base = fs::path(dir) / name;
    std::error_code ec;
    if (!fs::is_regular_file(fs::path(base.string() + ".keys"), ec)) return err("no such wallet: " + name);

    json removed = json::array();
    for (const char* suffix : {"", ".address.txt", ".keys"}) {
        const fs::path f(base.string() + suffix);
        ec.clear();
        if (!fs::exists(f, ec)) continue;
        if (!fs::remove(f, ec) || ec)
            return err("could not delete " + f.filename().string() + (ec ? ": " + ec.message() : std::string()));
        removed.push_back(f.filename().string());
    }
    return json{{"ok", true}, {"result", json{{"name", name}, {"removed", removed}}}};
}

void WalletRuntime::shutdown() {
    {
        std::lock_guard<std::mutex> g(m_qmu);
        if (m_stop) return;
        m_stop = true;
    }
    m_cv.notify_all();
    m_probeCv.notify_all();
    if (m_thread.joinable()) m_thread.join();
    if (m_probeThread.joinable()) m_probeThread.join();
    std::unique_lock<std::shared_timed_mutex> h(m_handleMu);
    if (m_wallet) {
        MONERO_Wallet_store(m_wallet, "");
        MONERO_WalletManager_closeWallet(m_wm, m_wallet, true);
        m_wallet = nullptr;
    }
}
