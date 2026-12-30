#include "mesh_frame_input.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace nekomote::asset_io
{
namespace
{
// Recognize a complete schema-6 sprite key in the order emitted by the offline
// sampler. All map sizes, keys and field states are part of the match. Other
// encodings, including a different map order, stay with the checked SAX reader.
class Cursor
{
  public:
    explicit Cursor(std::string_view bytes) : bytes_(bytes)
    {
    }

    std::size_t remaining() const
    {
        return bytes_.size();
    }

    bool binary(std::uint32_t& size)
    {
        if (bytes_.empty())
            return false;
        const auto tag = pop();
        return tag >= 0xc4 && tag <= 0xc6 && integer(1u << (tag - 0xc4), size);
    }

    bool array(std::uint32_t& size)
    {
        if (bytes_.empty())
            return false;
        const auto tag = pop();
        if (tag >= 0x90 && tag <= 0x9f)
        {
            size = tag - 0x90;
            return true;
        }
        return (tag == 0xdc && integer(2, size)) || (tag == 0xdd && integer(4, size));
    }

    bool frame(model::LayerFrame& frame)
    {
        if (!tag(0x83) || !key("time") || !number(frame.time) || !key("type"))
            return false;
        if (tag(0))
            return missing("content");
        frame.type = 3;
        frame.content.state = model::FieldState::Value;
        auto& c = frame.content.data;
        return tag(3) && value("content") && tag(0x8f) && missing("angle") && value("bm") &&
               blend(c.bm) && missing("color") && value("coord") && coordinates(c.coord) &&
               missing("flip") && value("icon") && text(c.icon) && missing("mask") && key("mesh") &&
               mesh_field(c.mesh) && missing("motion") && value("opa") && opacity(c.opa) &&
               missing("ox") && missing("oy") && value("src") && text(c.src) && missing("zx") &&
               missing("zy");
    }

  private:
    std::string_view bytes_;

    unsigned char pop()
    {
        const auto byte = static_cast<unsigned char>(bytes_.front());
        bytes_.remove_prefix(1);
        return byte;
    }

    bool tag(unsigned char expected)
    {
        if (bytes_.empty() || static_cast<unsigned char>(bytes_.front()) != expected)
            return false;
        bytes_.remove_prefix(1);
        return true;
    }

    bool integer(std::size_t length, std::uint32_t& result)
    {
        if (bytes_.size() < length)
            return false;
        result = 0;
        for (std::size_t i = 0; i < length; ++i)
            result = (result << 8) | pop();
        return true;
    }

    bool number(float& output)
    {
        if (bytes_.empty())
            return false;
        const auto code = pop();
        if (code <= 0x7f)
        {
            output = code;
            return true;
        }
        std::uint32_t bits;
        if (code < 0xcc || code > 0xce || !integer(1u << (code - 0xcc), bits))
            return false;
        output = static_cast<float>(bits);
        return true;
    }

    bool key(std::string_view name)
    {
        if (!tag(static_cast<unsigned char>(0xa0 + name.size())) ||
            bytes_.substr(0, name.size()) != name)
            return false;
        bytes_.remove_prefix(name.size());
        return true;
    }

    bool missing(std::string_view name)
    {
        return key(name) && tag(0x81) && key("state") && tag(0);
    }
    bool value(std::string_view name)
    {
        return key(name) && tag(0x82) && key("state") && tag(2) && key("value");
    }

    bool blend(model::Field<int>& field)
    {
        if (bytes_.empty() || static_cast<unsigned char>(bytes_.front()) > 0x7f)
            return false;
        field = {model::FieldState::Value, pop()};
        return true;
    }
    bool opacity(model::Field<float>& field)
    {
        field.state = model::FieldState::Value;
        return number(field.data);
    }
    bool coordinates(model::Field<std::array<float, 3>>& field)
    {
        field.state = model::FieldState::Value;
        return tag(0x93) && number(field.data[0]) && number(field.data[1]) && number(field.data[2]);
    }
    bool text(model::Field<std::string>& field)
    {
        if (bytes_.empty())
            return false;
        const auto code = pop();
        if (code < 0xa0 || code > 0xbf)
            return false;
        const auto length = static_cast<std::size_t>(code - 0xa0);
        if (bytes_.size() < length)
            return false;
        field.state = model::FieldState::Value;
        field.data.assign(bytes_.data(), length);
        bytes_.remove_prefix(length);
        return true;
    }
    bool mesh_field(model::Field<model::MeshData>& field)
    {
        // Indexed sprites key only depth/opacity here. A null or malformed
        // field must still go through the full checked record decoder.
        if (tag(0x81))
            return key("state") && tag(0);
        if (!tag(0x82) || !key("state") || !tag(2) || !key("value"))
            return false;
        auto& bp = field.data.bp;
        std::uint32_t count;
        if (!tag(0x82) || !value("bp") || !array(count) || count != bp.data.size())
            return false;
        field.state = bp.state = model::FieldState::Value;
        for (float& component : bp.data)
        {
            std::uint32_t bits;
            if (!tag(0xca) || !integer(4, bits))
                return false;
            static_assert(sizeof(component) == sizeof(bits));
            std::memcpy(&component, &bits, sizeof(bits));
            if (!std::isfinite(component))
                return false;
        }
        return missing("cc");
    }
};
} // namespace

MeshFrameInput::MeshFrameInput(std::streambuf& source) : source_(source)
{
    auto* start = buffer_.data() + kHeader;
    setg(buffer_.data(), start, start);
}

void MeshFrameInput::refill()
{
    auto* start = buffer_.data() + kHeader;
    const auto left = egptr() - gptr();
    std::memmove(start, gptr(), static_cast<std::size_t>(left));
    auto* next = start + left;
    const auto size = source_.sgetn(next, buffer_.data() + buffer_.size() - next);
    setg(buffer_.data(), start, next + size);
}

MeshFrameInput::int_type MeshFrameInput::underflow()
{
    if (egptr() == gptr())
        refill();
    return egptr() == gptr() ? traits_type::eof() : traits_type::to_int_type(*gptr());
}

void MeshFrameInput::read_binary(std::vector<std::uint8_t>& payload)
{
    if (egptr() - gptr() < kHeader)
        refill();
    const std::string_view input(gptr(), static_cast<std::size_t>(egptr() - gptr()));
    Cursor cursor(input);
    std::uint32_t length;
    if (!cursor.binary(length) || !length)
        return;
    gbump(static_cast<int>(input.size() - cursor.remaining()));
    // Never allocate an unchecked bin32 length. Further growth is bounded
    // by bytes actually decompressed from the container.
    constexpr std::uint32_t kInitialLimit = 64 * 1024;
    payload.reserve(std::min(length, kInitialLimit));
    while (length)
    {
        if (egptr() == gptr())
        {
            refill();
            if (egptr() == gptr())
                throw std::runtime_error("truncated morph binary data");
        }
        const auto n = std::min(length, static_cast<std::uint32_t>(egptr() - gptr()));
        const auto* p = reinterpret_cast<const std::uint8_t*>(gptr());
        payload.insert(payload.end(), p, p + n);
        gbump(static_cast<int>(n));
        length -= n;
    }
    // Return the empty suffix to the SAX reader. It still processes a
    // binary value at this key and performs the usual structural checks.
    gbump(-2);
    gptr()[0] = static_cast<char>(0xc4);
    gptr()[1] = 0;
}

void MeshFrameInput::read_prefix(std::vector<model::LayerFrame>& frames)
{
    // Every recognized record is under 1 KiB. Speculation never advances the
    // stream until a full frame matches. Cap any speculative reservation.
    constexpr int kWindow = 1024;
    if (egptr() - gptr() < kWindow)
        refill();
    const auto view = [this]
    { return std::string_view(gptr(), static_cast<std::size_t>(egptr() - gptr())); };
    Cursor cursor(view());
    std::uint32_t count;
    if (!cursor.array(count) || count == 0)
        return;
    auto remaining = count;
    while (remaining)
    {
        model::LayerFrame frame;
        if (!cursor.frame(frame))
            break;
        if (remaining == count)
            frames.reserve(std::min(count, std::uint32_t{4096}));
        frames.push_back(std::move(frame));
        gbump(static_cast<int>(view().size() - cursor.remaining()));
        --remaining;
        if (remaining && egptr() - gptr() < kWindow)
            refill();
        cursor = Cursor(view());
    }
    if (remaining == count)
        return;
    // The enclosing SAX map still needs its array value. Present the exact
    // number of remaining records, including zero, without changing the file.
    gbump(-kHeader);
    gptr()[0] = static_cast<char>(0xdd);
    for (int i = 0; i < 4; ++i)
        gptr()[1 + i] = static_cast<char>(remaining >> (24 - 8 * i));
}
} // namespace nekomote::asset_io
