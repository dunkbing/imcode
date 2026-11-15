#pragma once

#include "pty.hpp"
#include <acp/transport.hpp>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// built-in ssh (libssh2): one connection per host, shared by the folder browser (sftp) and
// every agent started there (an exec channel each). safe to call from any thread.
namespace Ssh {

    struct Error {
        std::string message;
        bool needsSecret = false; // a password or key passphrase would let it through
    };

    struct Entry {
        std::string name;
        bool dir = false;
    };

    class Session : public std::enable_shared_from_this<Session> {
    public:
        ~Session();
        [[nodiscard]] bool alive() const;
        // absolute form of a path on the host ("." is the home folder)
        std::string realpath(const std::string& path, std::string& error);
        // names of the folders in path, sorted
        std::vector<std::string> listDirs(const std::string& path, std::string& error);
        // everything in path: folders first, then by name
        std::vector<Entry> list(const std::string& path, std::string& error);
        // the first `cap` bytes of a file
        std::string read(const std::string& path, size_t cap, std::string& error);
        // a file with these bytes, replacing one of that name; its folder is made (one level)
        bool write(const std::string& path, const std::string& bytes, std::string& error);
        // runs command; its stdin and stdout are the transport, stderr goes to onStderr
        std::unique_ptr<acp::Transport> exec(const std::string& command,
                                             std::function<void(const std::string&)> onStderr,
                                             std::string& error);
        // the login shell in a pty of that size, started in cwd (an absolute folder on the host)
        std::unique_ptr<Pty> shell(int cols, int rows, const std::string& cwd, std::string& error);
        struct Impl;
        std::unique_ptr<Impl> impl;
    };

    // the connection to `host` ("user@host", "user@host:port" or a Host of ~/.ssh/config),
    // opened when there is none. tries the ssh agent, the config's IdentityFile and the
    // default keys, then `secret` as password or passphrase. blocks. a secret that worked
    // is kept in memory for reconnects
    std::shared_ptr<Session> session(const std::string& host, const std::string& secret,
                                     Error& error);
    // there is a live connection to host: session() will not block on the network
    bool connected(const std::string& host);
    // tests the connection with a round trip and, when it went away, opens a new one. blocks;
    // false with the reason in error when the host cannot be reached
    bool check(const std::string& host, std::string& error);

    // what was typed for a host, as session() takes it: "ssh -p 2222 me@box" (a command
    // copied from a terminal) becomes "me@box:2222". other options are dropped
    std::string destination(const std::string& typed);

    // Host names of ~/.ssh/config
    std::vector<std::string> configHosts();

    // private keys kept in the system keychain, for phones that have no ~/.ssh: tried after the
    // default keys, with the typed secret as their passphrase
    std::vector<std::string> keyNames();
    // keeps a private key's text under name; false with the reason in error when it is not one
    bool importKey(const std::string& name, const std::string& pem, std::string& error);
    void removeKey(const std::string& name);
    // the one imported key to use for host (as session() takes it); empty = try them all
    void setHostKey(const std::string& host, const std::string& name);
    // whether a passphrase that unlocked an imported key is kept in the keychain (on at start)
    void rememberPassphrases(bool on);

    // a new ed25519 key pair: the private key in openssh's text format and the public key as
    // one authorized_keys line. nothing is stored
    // a passphrase encrypts the private key as openssh does (bcrypt rounds, aes256-ctr)
    bool makeKey(std::string& privateKey, std::string& publicKey, std::string& error,
                 const std::string& passphrase = "");
    // makeKey, kept under name; returns the public key line, empty with the reason in error
    // keepPassphrase also puts the passphrase in the keychain, as a typed one that worked is
    std::string generateKey(const std::string& name, std::string& error, const std::string& passphrase = "",
                            bool keepPassphrase = false);
    // the public key line of a generated key; empty for one that was imported
    std::string publicKey(const std::string& name);

} // namespace Ssh
