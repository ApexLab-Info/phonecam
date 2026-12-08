// Formato de paquete PhoneCam v1 (big-endian). Debe coincidir con Protocol.kt.
//
//  0  2  magic 'P','C'
//  2  1  version (1)
//  3  1  type
//  4  1  flags (bit0 = keyframe)
//  5  3  reserved
//  8  4  payload length (u32)
// 12  8  pts en microsegundos (u64)
// 20  .. payload
#pragma once

#include <cstddef>
#include <cstdint>

namespace pc {

constexpr uint8_t kVersion = 1;
constexpr size_t kHeaderSize = 20;
constexpr uint32_t kMaxPayload = 32u * 1024u * 1024u;

enum PacketType : uint8_t {
	kHello = 1,
	kConfig = 2,
	kVideo = 3,
	kPing = 4,
	kControl = 5,     // PC -> móvil: ajustes de transmisión elegidos en OBS
	kCameras = 6,     // móvil -> PC: lista de cámaras ("id\tetiqueta\n" por línea)
	kKeyframeReq = 7, // PC -> móvil: "mándame un keyframe ya" (se atrasó la decodificación)
};

enum : uint8_t { kFlagKeyframe = 1 };

enum Codec : uint8_t {
	kCodecH264 = 1,
	kCodecHevc = 2,
};

struct Header {
	uint8_t type;
	uint8_t flags;
	uint32_t length;
	uint64_t pts_us;
};

inline uint32_t rd32(const uint8_t *p)
{
	return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

inline uint16_t rd16(const uint8_t *p)
{
	return uint16_t((p[0] << 8) | p[1]);
}

inline void wr16(uint8_t *p, uint16_t v)
{
	p[0] = uint8_t(v >> 8);
	p[1] = uint8_t(v);
}

inline void wr32(uint8_t *p, uint32_t v)
{
	p[0] = uint8_t(v >> 24);
	p[1] = uint8_t(v >> 16);
	p[2] = uint8_t(v >> 8);
	p[3] = uint8_t(v);
}

inline bool parse_header(const uint8_t *b, Header &h)
{
	if (b[0] != 'P' || b[1] != 'C' || b[2] != kVersion)
		return false;
	h.type = b[3];
	h.flags = b[4];
	h.length = rd32(b + 8);
	h.pts_us = (uint64_t(rd32(b + 12)) << 32) | rd32(b + 16);
	return h.length <= kMaxPayload;
}

} // namespace pc
