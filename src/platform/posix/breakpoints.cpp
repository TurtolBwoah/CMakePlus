// `cmakeplus __footprint`: runs a program and tells which functions it entered.
#include <cmakeplus/platform/breakpoints.hpp>

#include <cmakeplus/diag/log.hpp>
#include <cmakeplus/platform/fs.hpp>

#include <fstream>
#include <iterator>
#include <map>
#include <set>

#if defined(__linux__) && defined(__x86_64__)
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <elf.h>
#include <fcntl.h>
#include <sys/ptrace.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

namespace cmakeplus::platform {

namespace {

struct Program {
    std::string bytes;
    std::map<std::uint64_t, std::vector<std::string_view>> functions;  // by address in the file's own numbering
    std::vector<Elf64_Phdr> code;  // executable segments
    std::uint64_t programHeaders = 0;  // their address in the same numbering
};

template <class T>
bool get(const std::string& b, std::uint64_t off, T& v) {
    if (off > b.size() || b.size() - off < sizeof v) return false;
    std::memcpy(&v, b.data() + off, sizeof v);
    return true;
}

bool readProgram(const std::string& path, Program& p) {
    auto bytes = readFile(fromUtf8(path));
    if (!bytes || !bytes->starts_with("\x7f" "ELF\x02\x01")) return false;
    p.bytes = std::move(*bytes);
    Elf64_Ehdr h;
    if (!get(p.bytes, 0, h) || h.e_machine != EM_X86_64) return false;
    for (std::uint64_t i = 0; i < h.e_phnum; ++i) {
        Elf64_Phdr ph;
        if (!get(p.bytes, h.e_phoff + i * sizeof ph, ph)) return false;
        if (ph.p_type != PT_LOAD) continue;
        if (ph.p_offset > p.bytes.size() || ph.p_filesz > p.bytes.size() - ph.p_offset) return false;
        if ((ph.p_flags & PF_X) != 0) p.code.push_back(ph);
        if (ph.p_offset <= h.e_phoff && h.e_phoff < ph.p_offset + ph.p_filesz) p.programHeaders = ph.p_vaddr + (h.e_phoff - ph.p_offset);
    }
    for (std::uint64_t i = 0; i < h.e_shnum; ++i) {
        Elf64_Shdr table, strings;
        if (!get(p.bytes, h.e_shoff + i * sizeof table, table)) return false;
        if (table.sh_type != SHT_SYMTAB || !get(p.bytes, h.e_shoff + table.sh_link * sizeof strings, strings)) continue;
        for (std::uint64_t at = 0; at + sizeof(Elf64_Sym) <= table.sh_size; at += sizeof(Elf64_Sym)) {
            Elf64_Sym s;
            if (!get(p.bytes, table.sh_offset + at, s)) return false;
            const auto type = ELF64_ST_TYPE(s.st_info);
            if ((type != STT_FUNC && type != STT_GNU_IFUNC) || s.st_shndx == SHN_UNDEF || s.st_size == 0) continue;
            const std::uint64_t name = strings.sh_offset + s.st_name;
            if (name >= p.bytes.size()) return false;
            p.functions[s.st_value].push_back(std::string_view(p.bytes.data() + name));
        }
    }
    return !p.functions.empty() && p.programHeaders != 0;
}

// readFile goes by a file's size, which is 0 in /proc.
std::string readProc(pid_t pid, const char* name) {
    std::ifstream in("/proc/" + std::to_string(pid) + "/" + name, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

// Where the kernel put the program: the difference to the file's addresses.
std::optional<std::uint64_t> loadBias(pid_t pid, const Program& p) {
    const std::string auxv = readProc(pid, "auxv");
    for (std::size_t at = 0; at + 16 <= auxv.size(); at += 16) {
        std::uint64_t kind = 0, value = 0;
        std::memcpy(&kind, auxv.data() + at, 8);
        std::memcpy(&value, auxv.data() + at + 8, 8);
        if (kind == AT_PHDR) return value - p.programHeaders;
    }
    return std::nullopt;
}

// A process that runs the program: where it is there, and its memory.
struct Process {
    std::uint64_t bias = 0;
    int memory = -1;
    Process(pid_t pid, std::uint64_t b) : bias(b), memory(::open(("/proc/" + std::to_string(pid) + "/mem").c_str(), O_WRONLY | O_CLOEXEC)) {}
    ~Process() {
        if (memory >= 0) ::close(memory);
    }
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;

    [[nodiscard]] bool write(std::uint64_t at, std::string_view bytes) const {
        while (!bytes.empty()) {
            const ssize_t n = ::pwrite(memory, bytes.data(), bytes.size(), static_cast<off_t>(at + bias));
            if (n <= 0) return false;
            at += static_cast<std::uint64_t>(n);
            bytes.remove_prefix(static_cast<std::size_t>(n));
        }
        return true;
    }
};

bool plant(const Process& to, const Program& p) {
    for (const auto& ph : p.code) {
        std::string code = p.bytes.substr(ph.p_offset, ph.p_filesz);
        for (auto f = p.functions.lower_bound(ph.p_vaddr); f != p.functions.end() && f->first < ph.p_vaddr + ph.p_filesz; ++f)
            code[f->first - ph.p_vaddr] = '\xCC';
        if (!to.write(ph.p_vaddr, code)) return false;
    }
    return true;
}

std::string programOf(pid_t pid) {
    std::error_code ec;
    return toUtf8(std::filesystem::read_symlink("/proc/" + std::to_string(pid) + "/exe", ec));
}

[[noreturn]] void endLike(int status) {
    if (WIFSIGNALED(status)) {
        ::signal(WTERMSIG(status), SIG_DFL);
        ::raise(WTERMSIG(status));
        ::_exit(128 + WTERMSIG(status));
    }
    ::_exit(WEXITSTATUS(status));
}

}  // namespace

int runWithBreakpoints(const std::string& namesFile, const std::vector<std::string>& command) {
    Program p;
    bool known = readProgram(command.front(), p);
    int gate[2];
    if (::pipe2(gate, O_CLOEXEC) != 0) return 127;
    const pid_t child = ::fork();
    if (child < 0) return 127;
    if (child == 0) {
        char go = 0;
        ::close(gate[1]);
        while (::read(gate[0], &go, 1) < 0 && errno == EINTR) {
        }
        std::vector<char*> argv;
        for (const auto& a : command) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        ::execv(argv[0], argv.data());
        std::perror(argv[0]);
        ::_exit(127);
    }
    ::close(gate[0]);
    constexpr unsigned kOptions = PTRACE_O_EXITKILL | PTRACE_O_TRACECLONE | PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK | PTRACE_O_TRACEEXEC;
    // Without it (a sandbox that forbids it, say) the program just runs.
    known = ::ptrace(PTRACE_SEIZE, child, nullptr, kOptions) == 0 && known;
    ::close(gate[1]);

    std::error_code ec;
    const std::string program = toUtf8(std::filesystem::canonical(fromUtf8(command.front()), ec));
    std::map<pid_t, Process> running;  // the program, by process
    std::set<std::uint64_t> entered;
    const auto processOf = [](pid_t thread) {
        const std::string text = readProc(thread, "status");
        const auto at = text.find("\nTgid:");
        return at == std::string::npos ? thread : static_cast<pid_t>(std::atoi(text.c_str() + at + 6));
    };
    std::map<pid_t, pid_t> threads;  // to their process
    int ended = 0;
    while (true) {
        int status = 0;
        const pid_t pid = ::waitpid(-1, &status, __WALL);
        if (pid < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (WIFEXITED(status) || WIFSIGNALED(status)) {
            threads.erase(pid);
            running.erase(pid);
            if (pid != child) continue;
            ended = status;
            break;  // what it left behind ends with us
        }
        if (!WIFSTOPPED(status)) continue;
        const int signal = WSTOPSIG(status);
        const int event = status >> 16;
        if (event == PTRACE_EVENT_EXEC) {
            threads.clear();  // numbers change when a thread other than the first does it
            running.erase(pid);
            const std::string now = programOf(pid);
            if (now == program) {
                const auto bias = known ? loadBias(pid, p) : std::nullopt;
                if (!bias || !plant(running.try_emplace(pid, pid, *bias).first->second, p)) known = false;
            }
            ::ptrace(PTRACE_CONT, pid, nullptr, nullptr);
            continue;
        }
        if (event == PTRACE_EVENT_STOP) {
            const bool group = signal == SIGSTOP || signal == SIGTSTP || signal == SIGTTIN || signal == SIGTTOU;
            ::ptrace(group ? PTRACE_LISTEN : PTRACE_CONT, pid, nullptr, nullptr);
            continue;
        }
        if (event != 0) {  // a new thread or process, which is followed too
            unsigned long number = 0;
            if ((event == PTRACE_EVENT_FORK || event == PTRACE_EVENT_VFORK || event == PTRACE_EVENT_CLONE) &&
                ::ptrace(PTRACE_GETEVENTMSG, pid, nullptr, &number) == 0) {
                const auto made = static_cast<pid_t>(number);
                const auto from = running.find(processOf(pid));
                if (from != running.end()) running.try_emplace(processOf(made), processOf(made), from->second.bias);
            }
            ::ptrace(PTRACE_CONT, pid, nullptr, nullptr);
            continue;
        }
        if (signal == SIGTRAP) {
            auto t = threads.find(pid);
            if (t == threads.end()) t = threads.emplace(pid, processOf(pid)).first;
            if (const auto in = running.find(t->second); in != running.end()) {
                const auto rip = static_cast<std::uint64_t>(::ptrace(PTRACE_PEEKUSER, pid, offsetof(user_regs_struct, rip), nullptr));
                const std::uint64_t at = rip - 1 - in->second.bias;
                if (p.functions.contains(at)) {
                    entered.insert(at);
                    for (const auto& ph : p.code) {
                        if (at < ph.p_vaddr || at >= ph.p_vaddr + ph.p_filesz) continue;
                        const auto code = std::string_view(p.bytes).substr(ph.p_offset + (at - ph.p_vaddr), 1);
                        // Once is enough: also for the processes that the others will start.
                        for (const auto& [other, process] : running)
                            if (!process.write(at, code) && other == t->second) known = false;
                    }
                    ::ptrace(PTRACE_POKEUSER, pid, offsetof(user_regs_struct, rip), rip - 1);
                    ::ptrace(PTRACE_CONT, pid, nullptr, nullptr);
                    continue;
                }
            }
        }
        ::ptrace(PTRACE_CONT, pid, nullptr, static_cast<long>(signal));
    }
    std::string names;
    if (!known) names = "?\n";
    else
        for (const auto at : entered)
            for (const auto n : p.functions[at]) names.append(n) += '\n';
    // At once: other parts of the test may be adding theirs.
    if (const int fd = ::open(namesFile.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644); fd >= 0) {
        if (::write(fd, names.data(), names.size()) != static_cast<ssize_t>(names.size()) && ::write(fd, "\n?\n", 3) != 3)
            ::unlink(namesFile.c_str());
        ::close(fd);
    }
    endLike(ended);
}

}  // namespace cmakeplus::platform

#endif
