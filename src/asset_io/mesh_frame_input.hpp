#pragma once

#include <nekomote/model/asset.hpp>

#include <array>
#include <streambuf>
#include <vector>

namespace nekomote::asset_io
{
// A bounded lookahead over the decompressed MessagePack stream. The SAX reader
// calls read_prefix only between a layer's frame_list key and its array value.
class MeshFrameInput final : public std::streambuf
{
  public:
    explicit MeshFrameInput(std::streambuf& source);
    void read_prefix(std::vector<model::LayerFrame>& frames);

  private:
    int_type underflow() override;
    void refill();

    std::streambuf& source_;
    // Leave room to return an array32 header preceding an unconsumed suffix.
    static constexpr int kHeader = 5;
    std::array<char, 16384 + kHeader> buffer_;
};
} // namespace nekomote::asset_io
