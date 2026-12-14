// fixtures/temp_file.h
#pragma once
//
// RAII 临时文件：
//   temp_file t("/tmp/lbcommon_test_XXXXXX");
//   t.fd()   返回 int fd（>=0）
//   t.path() 返回 const char* 路径
//   t.write(buf, len)  写入
//   t.close_fd()       关闭 fd 但保留文件
//   析构自动 close + unlink
//
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <string>
#include <vector>

class temp_file {
public:
    explicit temp_file(const std::string& prefix = "/tmp/lbcommon_test_") {
        std::string tmpl = prefix + "XXXXXX";
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        fd_ = mkstemp(buf.data());
        if (fd_ >= 0) path_ = buf.data();
    }
    ~temp_file() {
        if (fd_ >= 0) ::close(fd_);
        if (!path_.empty()) ::unlink(path_.c_str());
    }
    int fd() const { return fd_; }
    const char* path() const { return path_.c_str(); }
    const std::string& str() const { return path_; }
    void close_fd() { if (fd_ >= 0) { ::close(fd_); fd_ = -1; } }
    ssize_t write(const void* p, size_t n) {
        return fd_ >= 0 ? ::write(fd_, p, n) : -1;
    }
private:
    std::string path_;
    int fd_ = -1;
};

inline temp_file make_temp_with_content(const std::string& prefix,
                                        const std::string& content) {
    temp_file t(prefix);
    if (t.fd() >= 0) t.write(content.data(), content.size());
    return t;
}