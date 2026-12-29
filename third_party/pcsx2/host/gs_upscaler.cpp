#include "gs_upscaler.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <immintrin.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace
{
constexpr int kChannels = 64, kSlices = kChannels / 4; // four channels in one float4
constexpr int kPad = 12;                               // pixels of surroundings the network sees at the borders
constexpr int kLayerWeights = kSlices * 9 * kChannels; // float4 of one layer, then its biases and slopes
constexpr int kLayerSize = kLayerWeights + 2 * kSlices;
constexpr int kPart = 9 * kChannels;                   // float4 of weights for the channels of one float4
constexpr int kAtOnce = 1;                             // float4 of channels made by one dispatch

const char kNetworkPart[] = "0.65"; // of the result; the rest is the smooth original

// Every layer is the same 3x3 convolution from 64 to 64 channels with a PReLU; the first and the last have zeros where
// they have fewer channels. The last one gives 4x4 pixels of three colours for each pixel, added to the input.
const char kShaders[] = R"(
cbuffer Settings : register(b0) { uint Width, Height, Slice, KeepRange; uint Pad, OutWidth, OutHeight, Unused; };
cbuffer Net : register(b1) { float4 Weights[AT_ONCE * 576]; float4 Bias[AT_ONCE]; float4 Slope[AT_ONCE]; };
Texture2DArray<float4> In : register(t1); // outside of the picture it reads zeros, as the network wants
StructuredBuffer<float4> Source : register(t2);
StructuredBuffer<float4> Lost : register(t3);
RWStructuredBuffer<float4> Out : register(u0);
RWStructuredBuffer<uint> Pixels : register(u1);
RWTexture2DArray<float4> Features : register(u2);

// The weights are constants and the loops are unrolled: many times faster than reading them from a buffer,
// as are the channels in textures of half floats.
[numthreads(8, 8, 1)]
void Convolve(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= Width || id.y >= Height)
		return;
	float4 sum[AT_ONCE];
	uint o, k, s;
	[unroll] for (o = 0; o < AT_ONCE; o++)
		sum[o] = Bias[o];
	[unroll] for (k = 0; k < 9; k++)
	{
		const int2 p = int2(id.xy) + int2(k % 3, k / 3) - 1;
		[unroll] for (s = 0; s < 16; s++)
		{
			const float4 v = In.Load(int4(p, s, 0));
			[unroll] for (o = 0; o < AT_ONCE; o++)
			{
				const uint w = o * 576 + k * 64 + s * 4;
				sum[o] += v.x * Weights[w] + v.y * Weights[w + 1] + v.z * Weights[w + 2] + v.w * Weights[w + 3];
			}
		}
	}
	[unroll] for (o = 0; o < AT_ONCE; o++)
		Features[uint3(id.xy, Slice + o)] = max(sum[o], 0) + Slope[o] * min(sum[o], 0);
}

float3 Big(uint2 p) // the network's picture
{
	const uint2 small = p >> 2, in4 = p & 3;
	const uint i = small.y * Width + small.x;
	return Source[i].rgb + float3(In.Load(int4(small, in4.y, 0))[in4.x], In.Load(int4(small, 4 + in4.y, 0))[in4.x],
		In.Load(int4(small, 8 + in4.y, 0))[in4.x]);
}

// What the network changed on the average of each original pixel: given back, so that no colour drifts.
[numthreads(8, 8, 1)]
void Compare(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= Width || id.y >= Height)
		return;
	float3 sum = 0;
	[loop] for (uint k = 0; k < 16; k++)
		sum += Big(id.xy * 4 + uint2(k & 3, k >> 2));
	const uint i = id.y * Width + id.x;
	Out[i] = float4(Source[i].rgb - sum / 16, 0);
}

void Range(int2 m, out float3 low, out float3 high) // of the 3x3 pixels there
{
	low = 1e9, high = -1e9;
	[loop] for (int k = 0; k < 9; k++)
	{
		const float3 v = Source[(m.y + k / 3 - 1) * (int)Width + m.x + k % 3 - 1].rgb;
		low = min(low, v), high = max(high, v);
	}
}

float4 Curve(float t) // Catmull-Rom
{
	return float4(t * (-0.5 + t * (1 - 0.5 * t)), 1 + t * t * (-2.5 + 1.5 * t), t * (0.5 + t * (2 - 1.5 * t)), t * t * (-0.5 + 0.5 * t));
}

float3 Smooth(uint2 a, float2 f) // the original, enlarged without the network
{
	const float4 x = Curve(f.x), y = Curve(f.y);
	float3 sum = 0;
	[loop] for (uint k = 0; k < 16; k++)
		sum += Source[(a.y + (k >> 2) - 1) * Width + a.x + (k & 3) - 1].rgb * x[k & 3] * y[k >> 2];
	return sum;
}

[numthreads(8, 8, 1)]
void Join(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= OutWidth || id.y >= OutHeight)
		return;
	const uint2 p = id.xy + Pad * 4;
	const float2 q = (p + 0.5) / 4 - 0.5;
	const uint2 a = uint2(q);
	const float2 f = q - a;
	const uint i = a.y * Width + a.x;
	float3 c = Big(p) + lerp(lerp(Lost[i].rgb, Lost[i + 1].rgb, f.x), lerp(Lost[i + Width].rgb, Lost[i + Width + 1].rgb, f.x), f.y);
	const int2 m = p >> 2;
	float3 low, high;
	if (KeepRange) // transparency: never outside of what is around it
	{
		Range(m, low, high);
		c = clamp(c, low, high);
	}
	else
	{
		// Left alone the network draws carved stone as a cartoon, with thick black lines. So it never gets darker or
		// lighter than the original is around there, and a part of the smooth original stays in it.
		float3 l[4], h[4];
		[unroll] for (int k = 0; k < 4; k++)
			Range(int2(a) + int2(k & 1, k >> 1), l[k], h[k]);
		low = lerp(lerp(l[0], l[1], f.x), lerp(l[2], l[3], f.x), f.y);
		high = lerp(lerp(h[0], h[1], f.x), lerp(h[2], h[3], f.x), f.y);
		c = lerp(Smooth(a, f), clamp(c, low, high), NETWORK_PART);
	}
	const uint3 b = uint3(saturate(c) * 255 + 0.5);
	Pixels[id.y * OutWidth + id.x] = b.r | b.g << 8 | b.b << 16;
}
)";

struct Settings
{
	uint32_t width, height, slice, keepRange, pad, outWidth, outHeight, unused;
};
} // namespace

namespace gsup
{
struct Upscaler::Device
{
	struct Buffer
	{
		ComPtr<ID3D11Buffer> buffer;
		ComPtr<ID3D11ShaderResourceView> srv;
		ComPtr<ID3D11UnorderedAccessView> uav;
		UINT count = 0;
	};
	ComPtr<ID3D11Device> dev;
	ComPtr<ID3D11DeviceContext> ctx;
	ComPtr<ID3D11ComputeShader> convolve, compare, join;
	ComPtr<ID3D11Buffer> settings, staging;
	ComPtr<ID3D11Query> done;
	std::vector<ComPtr<ID3D11Buffer>> net; // for each layer, for each dispatch
	struct Features // the channels, four in each slice
	{
		ComPtr<ID3D11Texture2D> texture;
		ComPtr<ID3D11ShaderResourceView> srv;
		ComPtr<ID3D11UnorderedAccessView> uav;
	};
	Features features[2];
	int width = 0, height = 0;
	Buffer source, lost, pixels;
	int layers = 0;

	bool Make(Buffer& b, UINT stride, UINT count, const void* data = nullptr)
	{
		if (!data && b.count >= count)
			return true;
		b = {};
		D3D11_BUFFER_DESC d = {};
		d.ByteWidth = stride * count;
		d.Usage = D3D11_USAGE_DEFAULT;
		d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		d.StructureByteStride = stride;
		const D3D11_SUBRESOURCE_DATA initial = {data, 0, 0};
		if (FAILED(dev->CreateBuffer(&d, data ? &initial : nullptr, &b.buffer)) ||
			FAILED(dev->CreateShaderResourceView(b.buffer.Get(), nullptr, &b.srv)) ||
			FAILED(dev->CreateUnorderedAccessView(b.buffer.Get(), nullptr, &b.uav)))
			return false;
		b.count = count;
		return true;
	}

	bool Size(int w, int h) // exactly this size: what is outside has to read as zero
	{
		if (w == width && h == height)
			return true;
		width = height = 0;
		const D3D11_TEXTURE2D_DESC d = {static_cast<UINT>(w), static_cast<UINT>(h), 1, kSlices, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0},
			D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0};
		for (Features& f : features)
		{
			f = {};
			if (FAILED(dev->CreateTexture2D(&d, nullptr, &f.texture)) ||
				FAILED(dev->CreateShaderResourceView(f.texture.Get(), nullptr, &f.srv)) ||
				FAILED(dev->CreateUnorderedAccessView(f.texture.Get(), nullptr, &f.uav)))
				return false;
		}
		width = w, height = h;
		return true;
	}

	bool Compile(const char* entry, ComPtr<ID3D11ComputeShader>& shader)
	{
		ComPtr<ID3DBlob> code, errors;
		const std::string atOnce = std::to_string(kAtOnce);
		const D3D_SHADER_MACRO macros[] = {{"AT_ONCE", atOnce.c_str()}, {"NETWORK_PART", kNetworkPart}, {}};
		if (FAILED(D3DCompile(kShaders, sizeof(kShaders) - 1, nullptr, macros, nullptr, entry, "cs_5_0",
				D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors)))
		{
			std::printf("[textures] %s: %s\n", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
			return false;
		}
		return SUCCEEDED(dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader));
	}

	void Dispatch(ID3D11ComputeShader* shader, const Settings& s, const Features& in, ID3D11UnorderedAccessView* out, int slot, UINT w, UINT h)
	{
		ID3D11UnorderedAccessView* uavs[3] = {};
		ctx->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
		ctx->UpdateSubresource(settings.Get(), 0, nullptr, &s, 0, 0);
		ID3D11ShaderResourceView* const srvs[3] = {in.srv.Get(), source.srv.Get(), slot == 0 ? nullptr : lost.srv.Get()};
		ctx->CSSetShaderResources(1, 3, srvs);
		uavs[slot] = out;
		ctx->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
		ctx->CSSetShader(shader, nullptr, 0);
		ctx->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
	}

	void Wait()
	{
		ctx->End(done.Get());
		ctx->Flush();
		while (ctx->GetData(done.Get(), nullptr, 0, 0) == S_FALSE)
			Sleep(1);
	}
};

Upscaler::Upscaler() = default;
Upscaler::~Upscaler() = default;

bool Upscaler::Open(const std::string& file)
{
	std::FILE* f = nullptr;
	if (fopen_s(&f, file.c_str(), "rb") != 0 || !f)
		return false;
	uint32_t head[2] = {};
	std::vector<uint16_t> half;
	if (std::fread(head, 4, 2, f) == 2 && head[0] == 0x3154454E && head[1] >= 2 && head[1] <= 100) // "NET1"
	{
		half.resize(static_cast<size_t>(head[1]) * kLayerSize * 4);
		half.resize(std::fread(half.data(), 2, half.size(), f));
	}
	std::fclose(f);
	if (half.empty() || half.size() != static_cast<size_t>(head[1]) * kLayerSize * 4)
		return false;
	std::vector<float> weights(half.size());
	for (size_t i = 0; i < half.size(); i++)
		weights[i] = _mm_cvtss_f32(_mm_cvtph_ps(_mm_cvtsi32_si128(half[i])));

	m = std::make_unique<Device>();
	m->layers = static_cast<int>(head[1]);
	const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
	if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &m->dev, nullptr, &m->ctx)))
		return false;
	ComPtr<IDXGIDevice> dxgi;
	if (SUCCEEDED(m->dev.As(&dxgi)))
		dxgi->SetGPUThreadPriority(-7);
	for (int layer = 0; layer < m->layers; layer++)
		for (int slice = 0; slice < kSlices; slice += kAtOnce)
		{
			const float* const from = &weights[static_cast<size_t>(layer) * kLayerSize * 4];
			std::vector<float> part(from + slice * kPart * 4, from + (slice + kAtOnce) * kPart * 4);
			for (const int more : {kLayerWeights, kLayerWeights + kSlices}) // biases, slopes
				part.insert(part.end(), from + (more + slice) * 4, from + (more + slice + kAtOnce) * 4);
			const D3D11_BUFFER_DESC b = {static_cast<UINT>(part.size() * 4), D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
			const D3D11_SUBRESOURCE_DATA data = {part.data(), 0, 0};
			if (FAILED(m->dev->CreateBuffer(&b, &data, &m->net.emplace_back())))
				return false;
		}
	D3D11_BUFFER_DESC d = {sizeof(Settings), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
	const D3D11_QUERY_DESC q = {D3D11_QUERY_EVENT, 0};
	return SUCCEEDED(m->dev->CreateBuffer(&d, nullptr, &m->settings)) && SUCCEEDED(m->dev->CreateQuery(&q, &m->done)) &&
	       m->Compile("Convolve", m->convolve) && m->Compile("Compare", m->compare) && m->Compile("Join", m->join);
}

bool Upscaler::Pass(const std::vector<float>& input, int width, int height, bool keepRange, std::vector<uint32_t>& out)
{
	const int w = width + 2 * kPad, h = height + 2 * kPad, count = w * h;
	const int ow = width * kTimes, oh = height * kTimes;
	if (!m->Size(w, h) ||
		!m->Make(m->source, 16, count) || !m->Make(m->lost, 16, count) || !m->Make(m->pixels, 4, ow * oh))
		return false;
	std::vector<uint64_t> first(count);
	for (int i = 0; i < count; i++)
		_mm_storel_epi64(reinterpret_cast<__m128i*>(&first[i]),
			_mm_cvtps_ph(_mm_blend_ps(_mm_loadu_ps(&input[static_cast<size_t>(i) * 4]), _mm_setzero_ps(), 8), 0));
	const float zero[4] = {};
	const D3D11_BOX part = {0, 0, 0, static_cast<UINT>(count * 16), 1, 1};
	m->ctx->ClearUnorderedAccessViewFloat(m->features[0].uav.Get(), zero);
	m->ctx->UpdateSubresource(m->features[0].texture.Get(), 0, nullptr, first.data(), w * 8, 0);
	m->ctx->UpdateSubresource(m->source.buffer.Get(), 0, &part, input.data(), 0, 0);
	ID3D11Buffer* const cb = m->settings.Get();
	m->ctx->CSSetConstantBuffers(0, 1, &cb);

	Settings s = {static_cast<uint32_t>(w), static_cast<uint32_t>(h), 0, keepRange, kPad, static_cast<uint32_t>(ow), static_cast<uint32_t>(oh), 0};
	int at = 0;
	for (int layer = 0; layer < m->layers; layer++, at ^= 1)
	{
		for (int slice = 0; slice < kSlices; slice += kAtOnce)
		{
			s.slice = static_cast<uint32_t>(slice);
			m->ctx->CSSetConstantBuffers(1, 1, m->net[(layer * kSlices + slice) / kAtOnce].GetAddressOf());
			m->Dispatch(m->convolve.Get(), s, m->features[at], m->features[at ^ 1].uav.Get(), 2, w, h);
		}
		m->ctx->Flush(); // in short pieces: the game's own drawing goes first
	}
	m->Dispatch(m->compare.Get(), s, m->features[at], m->lost.uav.Get(), 0, w, h);
	m->Dispatch(m->join.Get(), s, m->features[at], m->pixels.uav.Get(), 1, ow, oh);

	const UINT bytes = static_cast<UINT>(ow * oh * 4);
	D3D11_BUFFER_DESC d = {};
	if (m->staging)
		m->staging->GetDesc(&d);
	if (d.ByteWidth < bytes)
	{
		d = {bytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
		m->staging.Reset();
		if (FAILED(m->dev->CreateBuffer(&d, nullptr, &m->staging)))
			return false;
	}
	const D3D11_BOX used = {0, 0, 0, bytes, 1, 1};
	m->ctx->CopySubresourceRegion(m->staging.Get(), 0, 0, 0, 0, m->pixels.buffer.Get(), 0, &used);
	m->Wait();
	D3D11_MAPPED_SUBRESOURCE map;
	if (FAILED(m->ctx->Map(m->staging.Get(), 0, D3D11_MAP_READ, 0, &map)))
		return false;
	out.resize(static_cast<size_t>(ow) * oh);
	std::memcpy(out.data(), map.pData, bytes);
	m->ctx->Unmap(m->staging.Get(), 0);
	return true;
}

std::vector<uint32_t> Upscaler::Run(const uint32_t* pixels, int width, int height, bool wrap)
{
	const int w = width + 2 * kPad, h = height + 2 * kPad;
	uint32_t lowest = 255, highest = 0;
	for (int i = 0; i < width * height; i++)
	{
		lowest = std::min(lowest, pixels[i] >> 24);
		highest = std::max(highest, pixels[i] >> 24);
	}
	std::vector<float> colour(static_cast<size_t>(w) * h * 4), alpha(lowest != highest ? colour.size() : 0);
	const auto place = [wrap](int v, int size) { return wrap ? ((v % size) + size) % size : std::clamp(v, 0, size - 1); };
	const float strongest = 1.0f / static_cast<float>(std::max(highest, 1u));
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++)
		{
			const uint32_t p = pixels[place(y - kPad, height) * width + place(x - kPad, width)];
			float* const c = &colour[(static_cast<size_t>(y) * w + x) * 4];
			for (int k = 0; k < 3; k++)
				c[k] = static_cast<float>((p >> (8 * k)) & 255) / 255.0f;
			if (!alpha.empty())
				std::fill_n(&alpha[(static_cast<size_t>(y) * w + x) * 4], 3, static_cast<float>(p >> 24) * strongest);
		}
	std::vector<uint32_t> out, clear;
	if (!Pass(colour, width, height, false, out) || (!alpha.empty() && !Pass(alpha, width, height, true, clear)))
		return {};
	for (size_t i = 0; i < out.size(); i++)
		out[i] |= (clear.empty() ? highest : (((clear[i] >> 8) & 255) * highest + 127) / 255) << 24;
	return out;
}
} // namespace gsup
