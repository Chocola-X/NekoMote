#pragma once

#include <nekomote/model/asset.hpp>

#include <array>
#include <cstdint>
#include <streambuf>
#include <vector>

namespace nekomote::asset_io
{
// A bounded lookahead over the decompressed MessagePack stream. The SAX reader
// can consume common records directly between a field name and its value.
class MeshFrameInput final : public std::streambuf
{
  public:
    explicit MeshFrameInput(std::streambuf& source);
    // Extract a nonempty morph bin into an empty payload, leaving a bin of
    // length zero for SAX. Leave all other values untouched.
    void read_binary(std::vector<std::uint8_t>& payload);
    void read_prefix(std::vector<model::LayerFrame>& frames);

  private:
    int_type underflow() override;
    void refill();

    std::streambuf& source_;
    // Space for a replacement array or bin header, even after a refill.
    static constexpr int kHeader = 5;
    std::array<char, 16384 + kHeader> buffer_;
};
} // namespace nekomote::asset_io
