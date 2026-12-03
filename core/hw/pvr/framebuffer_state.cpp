#include "framebuffer_state.h"
#include "Renderer_if.h"
#include "pvr_regs.h"
#include "cfg/option.h"
#include "rend/TexCache.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>

namespace framebufferState
{
namespace
{
using Clock = std::chrono::steady_clock;
// Pictures are refreshed a few times per second: decoding VRAM runs on the
// emulation thread and reading the renderer's output stalls the GPU.
constexpr u64 vramInterval = 6;	// vblanks
constexpr auto rendererInterval = std::chrono::milliseconds(100);	// per address
constexpr int rendererCaptureWidth = 640;
constexpr size_t maxRendererImages = 4;
constexpr int maxImagePixels = 2048 * 2048;
constexpr u32 addrMask = 0x00fffffc;

std::atomic<bool> capturing{};
std::atomic<u64> nextSerial{1};

struct RendererImage
{
	BufferImage image;
	Clock::time_point captured;
};

std::mutex mutex;	// protects everything below
Snapshot shared;	// registers, counters and the VRAM pictures
std::vector<RendererImage> rendererImages;

// Emulation thread only
struct Counters
{
	u64 vblanks = 0, renders = 0, textureRenders = 0, displayFlips = 0, directWrites = 0;
	u32 lastRenderAddr = 0, previousRenderAddr = 0;
	u32 lastDisplayAddr = 0;
} counters;
PixelBuffer<u32> pixels;

void decodeVram(u32 addr, BufferImage& image)
{
	FramebufferInfo info;
	info.update();
	// Read another buffer with the display's format and layout.
	const u32 fieldOffset = (info.fb_r_sof2 & addrMask) - (info.fb_r_sof1 & addrMask);
	info.fb_r_sof1 = addr;
	info.fb_r_sof2 = addr + fieldOffset;
	int width, height;
	ReadFramebuffer<BGRAPacker>(info, pixels, width, height);
	image.addr = addr;
	image.width = width;
	image.height = height;
	image.source = ImageSource::Vram;
	image.serial = nextSerial++;
	image.pixels.assign(pixels.data(), pixels.data() + (size_t)width * height);
}
}

void decodeDisplaySize(u32 fbRCtrl, u32 fbRSize, u32 fbRSof1, u32 fbRSof2, u32 spgControl,
		int& width, int& height)
{
	FB_R_CTRL_type ctrl{};
	ctrl.full = fbRCtrl;
	FB_R_SIZE_type size{};
	size.full = fbRSize;
	SPG_CONTROL_type spg{};
	spg.full = spgControl;
	width = (size.fb_x_size + 1) * 2;	// 16-bit words
	height = size.fb_y_size + 1;
	int modulus = (size.fb_modulus - 1) * 2;
	int bpp = 2;
	switch (ctrl.fb_depth)
	{
	case fbde_888:
		bpp = 3;
		width = width * 2 / 3;
		modulus = modulus * 2 / 3;
		break;
	case fbde_C888:
		bpp = 4;
		width /= 2;
		modulus /= 2;
		break;
	default:
		break;
	}
	if (spg.interlace)
	{
		if (width == modulus && fbRSof2 == fbRSof1 + (u32)(width * bpp))
			height *= 2;
	}
	else if (ctrl.vclk_div == 0)
	{
		height = std::min(height, 240);
	}
}

void setEnabled(bool enabled)
{
	if (capturing.exchange(enabled) == enabled)
		return;
	if (!enabled)
	{
		// Release the pictures; counters restart on the next opening.
		const std::lock_guard<std::mutex> lock(mutex);
		shared = Snapshot{};
		rendererImages.clear();
	}
}

void onRender(u32 fbWSof1)
{
	if (!capturing)
		return;
	if (fbWSof1 & 0x1000000)
		counters.textureRenders++;
	else
	{
		counters.renders++;
		const u32 addr = fbWSof1 & addrMask;
		if (addr != counters.lastRenderAddr)
		{
			counters.previousRenderAddr = counters.lastRenderAddr;
			counters.lastRenderAddr = addr;
		}
	}
}

void onPresent(Renderer *renderer, u32 fbAddr)
{
	if (!capturing || renderer == nullptr)
		return;
	fbAddr &= addrMask;
	const Clock::time_point now = Clock::now();
	{
		const std::lock_guard<std::mutex> lock(mutex);
		for (const RendererImage& entry : rendererImages)
			if (entry.image.addr == fbAddr && now - entry.captured < rendererInterval)
				return;
	}
	std::vector<u8> rgb;
	int width = rendererCaptureWidth, height = 0;
	if (!renderer->GetLastFrame(rgb, width, height) || width <= 0 || height <= 0
			|| rgb.size() < (size_t)width * height * 3)
		return;
	RendererImage entry;
	entry.captured = now;
	entry.image.addr = fbAddr;
	entry.image.width = width;
	entry.image.height = height;
	entry.image.source = ImageSource::Renderer;
	entry.image.serial = nextSerial++;
	entry.image.pixels.resize((size_t)width * height);
	const u8 *src = rgb.data();
	for (u32& pixel : entry.image.pixels)
	{
		pixel = 0xff000000u | (src[0] << 16) | (src[1] << 8) | src[2];
		src += 3;
	}

	const std::lock_guard<std::mutex> lock(mutex);
	if (!capturing)
		return;
	auto it = std::find_if(rendererImages.begin(), rendererImages.end(),
			[fbAddr](const RendererImage& e) { return e.image.addr == fbAddr; });
	if (it != rendererImages.end())
		*it = std::move(entry);
	else
	{
		if (rendererImages.size() >= maxRendererImages)
			rendererImages.erase(std::min_element(rendererImages.begin(), rendererImages.end(),
					[](const RendererImage& a, const RendererImage& b) { return a.captured < b.captured; }));
		rendererImages.push_back(std::move(entry));
	}
}

void vblank(bool directWrite)
{
	if (!capturing)
	{
		if (counters.vblanks != 0)
		{
			counters = Counters{};
			pixels.deinit();
		}
		return;
	}
	counters.vblanks++;
	// A flip is a change of the displayed buffer between two vblanks.
	const u32 displayAddr = FB_R_SOF1 & addrMask;
	if (counters.vblanks > 1 && displayAddr != counters.lastDisplayAddr)
		counters.displayFlips++;
	counters.lastDisplayAddr = displayAddr;
	if (directWrite)
		counters.directWrites++;

	Snapshot snapshot;
	snapshot.valid = true;
	snapshot.vblanks = counters.vblanks;
	snapshot.fbRCtrl = FB_R_CTRL.full;
	snapshot.fbRSize = FB_R_SIZE.full;
	snapshot.fbRSof1 = FB_R_SOF1;
	snapshot.fbRSof2 = FB_R_SOF2;
	snapshot.fbWCtrl = FB_W_CTRL.full;
	snapshot.fbWLinestride = FB_W_LINESTRIDE.full;
	snapshot.fbWSof1 = FB_W_SOF1;
	snapshot.fbWSof2 = FB_W_SOF2;
	snapshot.fbXClip = FB_X_CLIP.full;
	snapshot.fbYClip = FB_Y_CLIP.full;
	snapshot.spgControl = SPG_CONTROL.full;
	snapshot.spgStatus = SPG_STATUS.full;
	snapshot.voControl = VO_CONTROL.full;
	snapshot.voStartX = VO_STARTX.full;
	snapshot.voStartY = VO_STARTY.full;
	snapshot.voBorderCol = VO_BORDER_COL.full;
	snapshot.scalerCtl = SCALER_CTL.full;
	snapshot.lastRenderAddr = counters.lastRenderAddr;
	snapshot.previousRenderAddr = counters.previousRenderAddr;
	snapshot.emulateFramebuffer = config::EmulateFramebuffer;
	snapshot.renders = counters.renders;
	snapshot.textureRenders = counters.textureRenders;
	snapshot.displayFlips = counters.displayFlips;
	snapshot.directWrites = counters.directWrites;
	decodeDisplaySize(snapshot.fbRCtrl, snapshot.fbRSize, snapshot.fbRSof1, snapshot.fbRSof2,
			snapshot.spgControl, snapshot.displayWidth, snapshot.displayHeight);

	// Front is what the display reads; back is the other buffer of the pair.
	const u32 frontAddr = displayAddr;
	u32 backAddr = counters.lastRenderAddr != frontAddr ? counters.lastRenderAddr : counters.previousRenderAddr;
	if (backAddr == frontAddr)
		backAddr = 0;
	const std::array<u32, BufferCount> addrs{ frontAddr, backAddr };

	// VRAM pictures, used when the renderer has no picture for an address
	// (frame buffer emulation, CPU-drawn frames, 2D games writing VRAM).
	const bool decode = counters.vblanks % vramInterval == 1;
	const bool sizeOk = snapshot.displayWidth > 0 && snapshot.displayHeight > 0
			&& snapshot.displayWidth * snapshot.displayHeight <= maxImagePixels;
	std::array<bool, BufferCount> decoded{};
	for (int i = 0; i < BufferCount; i++)
	{
		snapshot.buffers[i].addr = addrs[i];
		if (decode && addrs[i] != 0 && sizeOk && (i == Back || FB_R_CTRL.fb_enable))
		{
			decodeVram(addrs[i], snapshot.buffers[i]);
			decoded[i] = true;
		}
	}

	const std::lock_guard<std::mutex> lock(mutex);
	for (int i = 0; i < BufferCount; i++)
	{
		if (decoded[i])
			continue;
		BufferImage& previous = shared.buffers[i];
		// Keep the previous VRAM picture until the next decode, if it still
		// belongs to the same buffer. Otherwise show nothing for now.
		if (!decode && previous.addr == addrs[i])
			snapshot.buffers[i] = std::move(previous);
		else if (decode)
			snapshot.buffers[i].serial = nextSerial++;	// display disabled: drop the stale picture
	}
	shared = std::move(snapshot);
}

void get(Snapshot& snapshot)
{
	const std::lock_guard<std::mutex> lock(mutex);
	std::array<BufferImage, BufferCount> held;
	for (int i = 0; i < BufferCount; i++)
		held[i] = std::move(snapshot.buffers[i]);

	// Copy everything but the pictures.
	std::array<BufferImage, BufferCount> sharedBuffers;
	for (int i = 0; i < BufferCount; i++)
		sharedBuffers[i] = std::move(shared.buffers[i]);
	snapshot = shared;
	for (int i = 0; i < BufferCount; i++)
		shared.buffers[i] = std::move(sharedBuffers[i]);

	for (int i = 0; i < BufferCount; i++)
	{
		const BufferImage *source = &shared.buffers[i];
		// The renderer's output is the actual picture of a buffer unless frame
		// buffer emulation writes it to VRAM.
		if (!shared.emulateFramebuffer && source->addr != 0)
			for (const RendererImage& entry : rendererImages)
				if (entry.image.addr == source->addr)
				{
					source = &entry.image;
					break;
				}
		BufferImage& target = snapshot.buffers[i];
		if (held[i].serial == source->serial && held[i].addr == source->addr)
			target = std::move(held[i]);
		else
			target = *source;
		target.addr = shared.buffers[i].addr;
	}
}
}
