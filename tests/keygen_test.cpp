// a generated key must be read back by the system's ssh-keygen as the same public key,
// with and without a passphrase
#include "ssh.hpp"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sys/stat.h>

static bool check(const std::string& passphrase) {
    std::string priv, pub, error;
    if (!Ssh::makeKey(priv, pub, error, passphrase)) {
        std::cerr << error << "\n";
        return false;
    }
    const auto file = std::filesystem::temp_directory_path() / "imcode-keygen-test-key";
    std::ofstream(file) << priv;
    chmod(file.c_str(), 0600);
    const std::string pass = passphrase.empty() ? "''" : "'" + passphrase + "'";
    FILE* p = popen(("ssh-keygen -y -P " + pass + " -f '" + file.string() + "' 2>&1").c_str(), "r");
    char line[512] = "";
    if (!p || !fgets(line, sizeof line, p)) {
        std::cerr << "no output from ssh-keygen\n";
        return false;
    }
    pclose(p);
    std::filesystem::remove(file);
    std::string got = line;
    while (!got.empty() && got.back() == '\n') {
        got.pop_back();
    }
    const std::string want = pub.substr(0, pub.rfind(' ')); // ssh-keygen -y prints no comment
    if (got.substr(0, want.size()) != want) {
        std::cerr << "mismatch (passphrase \"" << passphrase << "\"):\n" << got << "\n" << want << "\n";
        return false;
    }
    return true;
}

int main() {
    return check("") && check("correct horse") ? 0 : 1;
}
