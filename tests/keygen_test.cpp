// a generated key must be read back by the system's ssh-keygen as the same public key
#include "ssh.hpp"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sys/stat.h>

int main() {
    std::string priv, pub, error;
    if (!Ssh::makeKey(priv, pub, error)) {
        std::cerr << error << "\n";
        return 1;
    }
    const auto file = std::filesystem::temp_directory_path() / "imcode-keygen-test-key";
    std::ofstream(file) << priv;
    chmod(file.c_str(), 0600);
    FILE* p = popen(("ssh-keygen -y -f '" + file.string() + "' 2>&1").c_str(), "r");
    char line[512] = "";
    if (!p || !fgets(line, sizeof line, p)) {
        std::cerr << "no output from ssh-keygen\n";
        return 1;
    }
    pclose(p);
    std::filesystem::remove(file);
    std::string got = line;
    while (!got.empty() && got.back() == '\n') {
        got.pop_back();
    }
    const std::string want = pub.substr(0, pub.rfind(' ')); // ssh-keygen -y prints no comment
    if (got.substr(0, want.size()) != want) {
        std::cerr << "mismatch:\n" << got << "\n" << want << "\n";
        return 1;
    }
    return 0;
}
