#pragma once
#include "types.h"
#include <array>
#include <vector>

struct Renderer;

// Snapshot of the PowerVR2 frame buffer registers and of the front and back
// buffers, for the frame buffer panel. Registers are captured on the
// emulation thread at vblank; rendered frames on the render thread.
namespace framebufferState
{
enum class ImageSource { None, Renderer, Vram };

struct BufferImage
{
	u32 addr = 0;	// frame buffer address this picture belongs to
	int width = 0, height = 0;
	u64 serial = 0;	// changes whenever the picture changes
	ImageSource source = ImageSource::None;
	std::vector<u32> pixels;	// 32-bit BGRA, top-down
};

enum { Front, Back, BufferCount };

struct Snapshot
{
	bool valid = false;
	u64 vblanks = 0;
	// Raw register values
	u32 fbRCtrl = 0, fbRSize = 0, fbRSof1 = 0, fbRSof2 = 0;
	u32 fbWCtrl = 0, fbWLinestride = 0, fbWSof1 = 0, fbWSof2 = 0;
	u32 fbXClip = 0, fbYClip = 0;
	u32 spgControl = 0, spgStatus = 0;
	u32 voControl = 0, voStartX = 0, voStartY = 0, voBorderCol = 0, scalerCtl = 0;
	// Last two distinct frame buffer addresses rendered to (render-to-texture excluded)
	u32 lastRenderAddr = 0, previousRenderAddr = 0;
	bool emulateFramebuffer = false;
	// Cumulative counters
	u64 renders = 0, textureRenders = 0, displayFlips = 0, directWrites = 0;
	// Decoded size of the displayed frame (pixels)
	int displayWidth = 0, displayHeight = 0;
	// Front: the displayed buffer. Back: the other buffer of a double-buffered
	// pair (latest or previous render target). addr 0 means unknown.
	std::array<BufferImage, BufferCount> buffers;
};

// Any thread. Capture only happens while enabled.
void setEnabled(bool enabled);
// Emulation thread hooks
void vblank(bool directWrite);
void onRender(u32 fbWSof1);
// Render thread: a TA render to frame buffer address fbAddr was just
// presented. Reads the renderer's output back (throttled per address).
void onPresent(Renderer *renderer, u32 fbAddr);
// Any thread. Copies the latest snapshot. Buffer pixels are only copied when
// their serial differs from the one already held in the caller's snapshot.
void get(Snapshot& snapshot);
// Decoded displayed size in pixels, as ReadFramebuffer computes it.
void decodeDisplaySize(u32 fbRCtrl, u32 fbRSize, u32 fbRSof1, u32 fbRSof2, u32 spgControl,
		int& width, int& height);
}
