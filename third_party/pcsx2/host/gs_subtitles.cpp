// SPDX-License-Identifier: GPL-3.0+
// Subtitles drawn over the finished picture. The letters are real outlines drawn for the output resolution, so
// they are as sharp as the display allows. A thread of its own lays them out; the picture never waits for it.
#include "gs_subtitles.h"
#include "gs_kept_state.h"

#include <windows.h>
#include <objidl.h>

#include <algorithm>
namespace Gdiplus
{
using std::max;
using std::min;
} // namespace Gdiplus
#define GDIPVER 0x0110
#include <gdiplus.h>

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

using subtitles::Line;

namespace
{
// Parts of the picture's height.
constexpr float kLetterSize = 0.034f, kRowPitch = 0.042f, kBottomMargin = 0.055f;
constexpr float kOutline = 0.055f; // part of the letter's size, on each side
constexpr int kFieldsKept = 8;     // the game repeats the line every frame; it goes when the game stops doing so

struct Picture
{
	Line line;
	int width = 0, height = 0;
	float border = 0.0f; // from the edge to the first letter
	std::vector<uint32_t> pixels; // BGRA, colours already multiplied by the coverage
};

std::mutex s_mutex;
std::condition_variable s_work;
std::thread s_thread;
struct Shown
{
	Line line;
	std::shared_ptr<const Picture> picture;
	int fieldsLeft;
	bool waiting; // to be drawn
};
std::vector<Shown> s_shown;
int s_outputHeight = 1080;
bool s_stop = false;

// The colours of the game's letters: white, red, green, blue.
constexpr uint8_t kColours[4][3] = {{236, 236, 228}, {255, 84, 76}, {96, 220, 96}, {104, 136, 255}};

struct Run // letters of one colour in a row
{
	std::wstring text;
	int colour;
	bool shown;
	float x = 0.0f;
};
struct Row
{
	std::vector<Run> runs;
	float width = 0.0f;
};

std::vector<Row> Split(const std::string& text)
{
	std::vector<Row> rows(1);
	int colour = 0;
	bool shown = true, start = true;
	for (const unsigned char c : text)
	{
		if (c != '\n' && (c < '\1' || c > subtitles::kNotYet))
		{
			if (start)
				rows.back().runs.push_back({{}, colour, shown});
			start = false;
			rows.back().runs.back().text.push_back(c);
			continue;
		}
		start = true;
		if (c == '\n')
			rows.emplace_back();
		else if (c == subtitles::kNotYet)
			shown = false;
		else
			colour = c - '\1';
	}
	return rows;
}

using Pictures = std::vector<std::shared_ptr<const Picture>>;

std::shared_ptr<const Picture> Render(const Line& line, int outputHeight)
{
	using namespace Gdiplus;
	std::vector<Row> rows = Split(line.text);
	FontFamily georgia(L"Georgia");
	const FontFamily* family = georgia.IsAvailable() ? &georgia : FontFamily::GenericSerif();
	const float size = kLetterSize * outputHeight, pitch = kRowPitch * outputHeight, border = kOutline * size + 2.0f;
	const Font font(family, size, FontStyleRegular, UnitPixel);
	StringFormat format(StringFormat::GenericTypographic());
	format.SetFormatFlags(format.GetFormatFlags() | StringFormatFlagsMeasureTrailingSpaces);

	float width = 1.0f;
	{
		Bitmap dot(1, 1, PixelFormat32bppPARGB);
		Graphics g(&dot);
		g.SetTextRenderingHint(TextRenderingHintAntiAlias); // the widths of the outlines, not rounded to dots
		for (Row& row : rows)
		{
			for (Run& run : row.runs)
			{
				RectF r;
				g.MeasureString(run.text.c_str(), static_cast<INT>(run.text.size()), &font, PointF(0, 0), &format, &r);
				run.x = row.width;
				row.width += r.Width;
			}
			width = std::max(width, row.width);
		}
	}

	auto picture = std::make_shared<Picture>();
	picture->line = line;
	picture->border = border;
	picture->width = static_cast<int>(width + 2.0f * border + 1.0f);
	picture->height = static_cast<int>(pitch * rows.size() + size * 0.3f + 2.0f * border + 1.0f);
	picture->pixels.resize(static_cast<size_t>(picture->width) * picture->height);
	Bitmap bitmap(picture->width, picture->height, picture->width * 4, PixelFormat32bppPARGB,
		reinterpret_cast<BYTE*>(picture->pixels.data()));
	Graphics g(&bitmap);
	g.SetSmoothingMode(SmoothingModeAntiAlias8x8);
	g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
	Pen outline(Color(235, 0, 0, 0), 2.0f * kOutline * size);
	outline.SetLineJoin(LineJoinRound);
	for (size_t i = 0; i < rows.size(); i++)
	{
		const float left = line.Placed() ? border : (picture->width - rows[i].width) * 0.5f;
		GraphicsPath all(FillModeWinding), letters[std::size(kColours)];
		for (const Run& run : rows[i].runs)
		{
			if (!run.shown)
				continue;
			const PointF at(left + run.x, border + pitch * i);
			for (GraphicsPath* path : {&all, &letters[run.colour]})
				path->AddString(run.text.c_str(), static_cast<INT>(run.text.size()), family, FontStyleRegular, size, at, &format);
		}
		g.DrawPath(&outline, &all);
		for (size_t c = 0; c < std::size(kColours); c++)
		{
			letters[c].SetFillMode(FillModeWinding);
			const SolidBrush brush(Color(255, kColours[c][0], kColours[c][1], kColours[c][2]));
			g.FillPath(&brush, &letters[c]);
		}
	}
	g.Flush(FlushIntentionSync);
	return picture;
}

void Work()
{
	ULONG_PTR token = 0;
	const Gdiplus::GdiplusStartupInput input;
	if (Gdiplus::GdiplusStartup(&token, &input, nullptr) != Gdiplus::Ok)
		return;
	Render({"A"}, 1080); // reads the font before it is needed
	std::unique_lock lock(s_mutex);
	const auto waiting = [] { return std::ranges::find_if(s_shown, [](const Shown& s) { return s.waiting; }); };
	while (true)
	{
		s_work.wait(lock, [&] { return s_stop || waiting() != s_shown.end(); });
		if (s_stop)
			break;
		const auto next = waiting();
		next->waiting = false;
		const Line line = next->line;
		const int height = s_outputHeight;
		lock.unlock();
		auto picture = Render(line, height);
		lock.lock();
		for (Shown& s : s_shown) // unless it is gone by now
		{
			if (s.line.SamePlace(line))
				s.picture = picture;
		}
	}
	lock.unlock();
	Gdiplus::GdiplusShutdown(token);
}

Pictures Current()
{
	std::lock_guard lock(s_mutex);
	Pictures pictures;
	for (const Shown& s : s_shown)
	{
		if (s.picture) // the one before stays while the next is being drawn
			pictures.push_back(s.picture);
	}
	return pictures;
}

// Left, top, right and bottom in a picture of that size.
void Place(const Picture& p, float width, float height, float (&r)[4])
{
	const float scale = height / s_outputHeight;
	if (p.line.Placed())
	{
		r[0] = std::floor(width * 0.5f + (p.line.left - 0.5f) * height * 4.0f / 3.0f - p.border * scale);
		r[1] = std::floor(p.line.top * height - p.border * scale);
	}
	else
	{
		r[0] = std::floor((width - p.width * scale) * 0.5f);
		r[1] = std::floor(height * (1.0f - kBottomMargin) - p.height * scale);
	}
	r[2] = r[0] + p.width * scale;
	r[3] = r[1] + p.height * scale;
}

struct Gpu
{
	ComPtr<ID3D11Device1> device;
	ComPtr<ID3D11VertexShader> vs;
	ComPtr<ID3D11PixelShader> ps;
	ComPtr<ID3D11Buffer> rect;
	ComPtr<ID3D11SamplerState> sampler;
	ComPtr<ID3D11BlendState> blend;
	ComPtr<ID3D11RasterizerState> raster;
	std::vector<std::pair<std::shared_ptr<const Picture>, ComPtr<ID3D11ShaderResourceView>>> loaded;
	bool ready = false;

	bool Create(ID3D11Device1* d)
	{
		if (device.Get() == d)
			return ready;
		*this = {};
		device = d;
		constexpr char code[] = R"(
cbuffer Rect : register(b0) { float4 r; };
Texture2D t : register(t0); SamplerState s : register(s0);
struct V { float4 p : SV_Position; float2 u : TEXCOORD; };
V vs(uint i : SV_VertexID) { V o; o.u = float2(i & 1, i >> 1); o.p = float4(lerp(r.xy, r.zw, o.u), 0, 1); return o; }
float4 ps(V v) : SV_Target { return t.Sample(s, v.u); })";
		ComPtr<ID3DBlob> v, p;
		if (FAILED(D3DCompile(code, sizeof(code) - 1, nullptr, nullptr, nullptr, "vs", "vs_4_0", 0, 0, &v, nullptr)) ||
			FAILED(D3DCompile(code, sizeof(code) - 1, nullptr, nullptr, nullptr, "ps", "ps_4_0", 0, 0, &p, nullptr)))
			return false;
		const CD3D11_BUFFER_DESC rectDesc(16, D3D11_BIND_CONSTANT_BUFFER);
		CD3D11_SAMPLER_DESC samplerDesc(D3D11_DEFAULT);
		CD3D11_RASTERIZER_DESC rasterDesc(D3D11_DEFAULT);
		rasterDesc.CullMode = D3D11_CULL_NONE;
		CD3D11_BLEND_DESC blendDesc(D3D11_DEFAULT);
		blendDesc.RenderTarget[0] = {TRUE, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD,
			D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL};
		ready = SUCCEEDED(d->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs)) &&
				SUCCEEDED(d->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &ps)) &&
				SUCCEEDED(d->CreateBuffer(&rectDesc, nullptr, &rect)) &&
				SUCCEEDED(d->CreateSamplerState(&samplerDesc, &sampler)) &&
				SUCCEEDED(d->CreateRasterizerState(&rasterDesc, &raster)) &&
				SUCCEEDED(d->CreateBlendState(&blendDesc, &blend));
		if (!ready)
			std::fprintf(stderr, "[gs] the subtitles cannot be drawn\n");
		return ready;
	}

	ID3D11ShaderResourceView* Load(const std::shared_ptr<const Picture>& p)
	{
		for (const auto& [picture, view] : loaded)
		{
			if (picture == p)
				return view.Get();
		}
		const CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_B8G8R8A8_UNORM, p->width, p->height, 1, 1, D3D11_BIND_SHADER_RESOURCE,
			D3D11_USAGE_IMMUTABLE);
		const D3D11_SUBRESOURCE_DATA data = {p->pixels.data(), static_cast<UINT>(p->width) * 4u, 0};
		ComPtr<ID3D11Texture2D> texture;
		ComPtr<ID3D11ShaderResourceView> view;
		if (SUCCEEDED(device->CreateTexture2D(&desc, &data, &texture)))
			device->CreateShaderResourceView(texture.Get(), nullptr, &view);
		return loaded.emplace_back(p, view).second.Get();
	}
};
Gpu s_gpu;

} // namespace

void subtitles::Open(int outputHeight)
{
	s_outputHeight = std::max(1, outputHeight);
	s_stop = false;
	s_thread = std::thread(Work);
}

void subtitles::Close()
{
	if (!s_thread.joinable())
		return;
	{
		std::lock_guard lock(s_mutex);
		s_stop = true;
	}
	s_work.notify_one();
	s_thread.join();
	s_gpu = {};
}

void subtitles::Set(Line line)
{
	std::lock_guard lock(s_mutex);
	const bool message = !line.more;
	std::erase_if(s_shown, [&](const Shown& s) {
		return message && !s.line.more && (line.text.empty() || !s.line.SamePlace(line));
	});
	if (line.text.empty())
		return;
	auto shown = std::ranges::find_if(s_shown, [&](const Shown& s) { return s.line.SamePlace(line); });
	if (shown == s_shown.end())
		shown = s_shown.insert(shown, Shown{{}, nullptr, 0, false});
	shown->fieldsLeft = kFieldsKept;
	if (shown->line == line)
		return;
	shown->line = std::move(line);
	shown->waiting = true;
	s_work.notify_one();
}

void subtitles::Field()
{
	std::lock_guard lock(s_mutex);
	std::erase_if(s_shown, [](Shown& s) { return --s.fieldsLeft <= 0; });
}

void subtitles::Draw(ID3D11Device1* device, ID3D11DeviceContext1* context, int width, int height)
{
	const Pictures pictures = Current();
	if (!s_gpu.Create(device) || pictures.empty())
		return;

	const KeptState kept(context);
	const CD3D11_VIEWPORT viewport(0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height));
	context->OMSetBlendState(s_gpu.blend.Get(), nullptr, 0xFFFFFFFFu);
	context->OMSetDepthStencilState(nullptr, 0);
	context->RSSetViewports(1, &viewport);
	context->RSSetState(s_gpu.raster.Get());
	context->IASetInputLayout(nullptr);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	context->GSSetShader(nullptr, nullptr, 0);
	context->VSSetShader(s_gpu.vs.Get(), nullptr, 0);
	context->VSSetConstantBuffers(0, 1, s_gpu.rect.GetAddressOf());
	context->PSSetShader(s_gpu.ps.Get(), nullptr, 0);
	context->PSSetSamplers(0, 1, s_gpu.sampler.GetAddressOf());
	std::erase_if(s_gpu.loaded, [&](const auto& l) { return std::ranges::find(pictures, l.first) == pictures.end(); });
	for (const auto& picture : pictures)
	{
		ID3D11ShaderResourceView* view = s_gpu.Load(picture);
		if (!view)
			continue;
		float r[4];
		Place(*picture, static_cast<float>(width), static_cast<float>(height), r);
		const float ndc[4] = {r[0] * 2.0f / width - 1.0f, 1.0f - r[1] * 2.0f / height, r[2] * 2.0f / width - 1.0f,
			1.0f - r[3] * 2.0f / height};
		context->UpdateSubresource(s_gpu.rect.Get(), 0, nullptr, ndc, 0, 0);
		context->PSSetShaderResources(0, 1, &view);
		context->Draw(4, 0);
	}
}

static void BlendOne(const Picture& p, uint32_t* rgba, uint32_t width, uint32_t height)
{
	float r[4];
	Place(p, static_cast<float>(width), static_cast<float>(height), r);
	const float step = static_cast<float>(s_outputHeight) / height;
	const int right = std::min(static_cast<int>(width), static_cast<int>(r[2]));
	const int bottom = std::min(static_cast<int>(height), static_cast<int>(r[3]));
	for (int y = std::max(0, static_cast<int>(r[1])); y < bottom; y++)
	{
		for (int x = std::max(0, static_cast<int>(r[0])); x < right; x++)
		{
			const int sx = std::min(p.width - 1, static_cast<int>((x - r[0]) * step));
			const int sy = std::min(p.height - 1, static_cast<int>((y - r[1]) * step));
			const uint32_t s = p.pixels[static_cast<size_t>(sy) * p.width + sx], keep = 255u - (s >> 24);
			uint32_t& d = rgba[static_cast<size_t>(y) * width + x];
			const auto mix = [&](int from, int to) {
				return std::min(255u, ((s >> from) & 255u) + ((d >> to) & 255u) * keep / 255u) << to;
			};
			d = (d & 0xFF000000u) | mix(16, 0) | mix(8, 8) | mix(0, 16);
		}
	}
}

void subtitles::Blend(uint32_t* rgba, uint32_t width, uint32_t height)
{
	for (const auto& picture : Current())
		BlendOne(*picture, rgba, width, height);
}
