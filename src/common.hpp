#ifndef SHOREMETER_COMMON_HPP
#define SHOREMETER_COMMON_HPP

#include <cstdint>
#include <string>
#include <vector>

namespace shoremeter {

// SHA-256 用于回放清单中固定输入与 ELF 的指纹，复核者凭同一文件应得到同一哈希。
class Sha256 {
public:
    Sha256();
    void update(const uint8_t* data, size_t len);
    void update(const std::string& s) {
        update(reinterpret_cast<const uint8_t*>(s.data()), s.size());
    }
    std::string hex();  // 小写十六进制，调用后即终结

    static std::string ofFile(const std::string& path, bool* ok = nullptr);
    static std::string ofBytes(const std::string& bytes);

private:
    void transform(const uint8_t block[64]);
    void finalize();
    uint32_t state_[8];
    uint64_t bitlen_ = 0;
    uint8_t buffer_[64];
    size_t buffer_len_ = 0;
    bool finalized_ = false;
};

std::string jsonEscape(const std::string& s);

// 去除首尾空白。
std::string trim(const std::string& s);

// 按单字符分隔切分，保留空字段。
std::vector<std::string> split(const std::string& s, char sep);

// 解析整数；失败返回 false 且不写出。
bool parseInt(const std::string& s, long long& out);

// 读取整个文件为字节；失败返回 false。
bool readAll(const std::string& path, std::string& out);

// 读取所有行，去掉行尾 CR/LF；空文件返回 false。
bool readLines(const std::string& path, std::vector<std::string>& lines);

// 微安真值对应的额定误差界限：max(20 uA, 1% 真值)。
long long toleranceUa(long long truthUa);

}  // namespace shoremeter

#endif
