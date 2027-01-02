#pragma once
#include <cstdint>
#include <cstddef>

namespace airp::linux_port {

class AlsaOutput {
public:
    AlsaOutput() = default;
    ~AlsaOutput();

    bool open(unsigned int sample_rate = 44100, unsigned int channels = 2);
    void write_s16(const int16_t* samples, size_t frames);
    void close();

private:
    void* handle_ = nullptr;
};

} // namespace airp::linux_port
