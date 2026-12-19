#ifndef TVTERM_WEBTERM_H
#define TVTERM_WEBTERM_H

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

class WebTermServer {
public:
    WebTermServer() = default;
    ~WebTermServer();

    // Starts listening on 0.0.0.0:preferredPort (falling back to preferredPort+1..+20 if in use).
    // If dtachSocket is non-empty, attaches web clients via `dtach -a <dtachSocket> -r winch -z` in a forkpty().
    // Otherwise, if proxySocket is non-empty, connects to the built-in PTY proxy Unix socket.
    bool start(const std::string &dtachSocket, const std::string &proxySocket, int preferredPort = 9232);
    void stop();

    bool isRunning() const { return running.load(); }
    int port() const { return boundPort.load(); }
    int clientCount() const { return activeClients.load(); }
    std::string url() const;
    std::string lastError() const;

private:
    void acceptLoop();
    void handleClient(int clientFd);

    std::atomic<bool> running {false};
    std::atomic<int> listenFd {-1};
    std::atomic<int> boundPort {0};
    std::atomic<int> activeClients {0};
    std::string dtachSock;
    std::string proxySock;
    std::string lanIp;
    mutable std::mutex errMu;
    std::string errMsg;
    std::thread serverThread;
};

// Returns the best local LAN IPv4 address (e.g. "192.168.1.107"), falling back to "127.0.0.1".
std::string detectLanIp();

// Built-in PTY proxy used when dtach is not installed so the web terminal still works
// out-of-the-box on any machine. Forks the child inside a PTY, forwards local stdin/stdout/SIGWINCH,
// and listens on a Unix domain socket (stored in TVCLAUDE_PROXY_SOCK env var for the child)
// so WebTermServer can attach remote browser clients directly to the running tvclaude session.
// Returns the child's exit code (caller should exit with it) in the parent; returns -1 in the child
// so the child continues running TVTermApp.
int startBuiltinPtyProxyIfNeeded();

#endif
