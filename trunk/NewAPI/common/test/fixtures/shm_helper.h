// fixtures/shm_helper.h
#pragma once
//
// 共享内存唯一名生成 + RAII 清理：
//   shm_name n("/lb_test");    // 生成 "/lb_test_<pid>_<rand>"
//   n.c_str();                  // 用于 shm_open
//   n.open_and_truncate(size);  // 创建并 ftruncate 到 size 字节
//   n.open_existing();          // attach 已存在（其它进程场景）
//   析构：若 owns_，自动 shm_unlink + close
//
#include <string>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/mman.h>
#include <sys/stat.h>

class shm_name {
public:
    explicit shm_name(const std::string& prefix = "/lb_test_") {
        static thread_local unsigned seed = 0;
        if (seed == 0) seed = static_cast<unsigned>(std::time(nullptr)) ^ ::getpid();
        int r = std::rand();
        char buf[256];
        std::snprintf(buf, sizeof(buf), "%s%d_%d", prefix.c_str(), ::getpid(), r);
        name_ = buf;
    }
    const char* c_str() const { return name_.c_str(); }
    const std::string& str() const { return name_; }

    int open_and_truncate(size_t size) {
        int fd = ::shm_open(name_.c_str(), O_CREAT | O_RDWR, 0666);
        if (fd < 0) return -1;
        if (::ftruncate(fd, size) != 0) { ::close(fd); return -1; }
        owns_ = true;
        fd_ = fd;
        return fd;
    }
    int open_existing() {
        int fd = ::shm_open(name_.c_str(), O_RDWR, 0666);
        if (fd < 0) return -1;
        fd_ = fd;
        return fd;
    }
    void unlink_and_close() {
        if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
        if (owns_)   { ::shm_unlink(name_.c_str()); owns_ = false; }
    }
    // fork 后子进程调用：标记 owns_=false 让 RAII 不 unlink
    void release() { owns_ = false; }
    // 采用名字的所有权：段不是经 open_and_truncate 创建（如由库内部 shm_open 创建，
    // 库不负责 unlink）时，调用方在确认段可删除后调用本方法，析构时会 shm_unlink。
    void adopt() { owns_ = true; }
    // 删除 /dev/shm 中所有以 "<name>_" 开头的派生段并放弃所有权。
    // 适用于库内部按 "<name>_area_<id>" 等规则自建子段名的场景（如 shm_block_pool）：
    // 此时基础名本身可能从未被映射，adopt() 删不到任何东西，必须按前缀清理。
    void unlink_derived() {
        // shm_open 名带前导 '/'，而 /dev/shm 目录项不带——比较时先剥掉
        std::string base = name_;
        if (!base.empty() && base[0] == '/') base.erase(0, 1);
        std::string prefix = base + "_";
        DIR *d = ::opendir("/dev/shm");
        if (d) {
            struct dirent *ent;
            while ((ent = ::readdir(d)) != nullptr) {
                std::string fn = ent->d_name;
                if (fn.compare(0, prefix.size(), prefix) == 0) {
                    std::string full = "/" + fn;
                    ::shm_unlink(full.c_str());
                }
            }
            ::closedir(d);
        }
        owns_ = false;
    }
    ~shm_name() { unlink_and_close(); }
private:
    std::string name_;
    int fd_ = -1;
    bool owns_ = false;
};