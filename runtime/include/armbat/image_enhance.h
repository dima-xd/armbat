#pragma once

#include <cstdint>

// The picture on its way out.
//
// A guest draws into its window at the size the container laid it out for, and
// the compositor then stretches that buffer to the panel with plain bilinear
// filtering. The stretch is where the detail the guest actually drew is lost,
// so the last chance to put it back is here: between the guest's last draw and
// the swap that hands the frame to the compositor.
//
// The frame is redirected into an offscreen target with the colour, depth and
// stencil the guest asked for, the guest's framebuffer 0 is that target, and
// one of two output passes draws it into the real backbuffer before the swap.
// Nothing here adds pixels -- the buffer still has the guest's resolution.
//
//   * Sharpen runs AMD's FidelityFX CAS (Contrast Adaptive Sharpening, MIT) in
//     one full-screen pass: it keeps a high-contrast edge from turning into a
//     two-pixel ramp on the way to the panel. It costs one tap per neighbouring
//     pixel and never touches an edge it did not find.
//   * Smaa runs SMAA 1x (Enhanced Subpixel Morphological Antialiasing, MIT,
//     Jimenez et al.), the same morphology the original article describes
//     without any temporal component: an edge mask, blend weights looked up in
//     two tables, and a neighbourhood blend. It smooths geometry the guest
//     rasterised without multisampling, which sharpening cannot do anything
//     about. Three passes, six extra taps at worst.
//   * Xbrz runs xBRZ freescale's corner blend (Hyllian MIT; xBRZ GPL-3.0 with
//     the MAME exception) in one pass at the guest's resolution, adding no pixels.
//
// All these effects see the finished frame and nothing else, so they work for any
// engine, including the ones that never bind framebuffer zero themselves.
//
// Every call comes from the thread that owns the context, which is the thread
// the guest draws on. There is no lock on purpose: a lock here would be taken
// inside glBindFramebuffer, which runs thousands of times a frame.
namespace armbat::image {

enum class Mode : int {
    Off = 0,
    Sharpen = 1,
    Smaa = 2,
    Xbrz = 3,
};

// The initial mode. Runtime changes go through SetMode and apply at the next frame.
// `downscaled` means the guest frame is larger than the view, so the effect is skipped.
void Configure(int mode, bool downscaled = false);
// Updates the view scale until the first frame is taken over.
void SetDownscaled(bool downscaled);
void SetMode(int mode);
Mode Current();
bool Enabled();

// A window surface was created from `config`. The offscreen target has to carry
// the depth and stencil the guest's own configuration promised, or a 3D scene
// quietly loses its depth test the moment the frame is redirected.
void SurfaceCreated(void* display, void* config, void* surface);

// The surface is gone. The GL objects belong to the context, not the surface,
// so they stay for the next one; only the link goes.
void SurfaceDestroyed(void* surface);

// The draw surface of the current context, as eglMakeCurrent got it. The
// offscreen target only stands in for a surface that is really being presented.
void CurrentSurface(void* surface);

// The guest asked for framebuffer `requested` (0 is the window). Answers the id
// it has to be bound to instead, or `requested` unchanged when the frame is not
// being redirected.
unsigned FramebufferFor(unsigned requested);

// True for the id above: a guest that asks the driver what is bound has to hear
// zero, or it will treat its own window as someone else's render target.
bool IsInternalFramebuffer(unsigned id);

// The guest presents `surface`. Runs the pass into the real backbuffer; the
// caller swaps afterwards.
void Present(void* display, void* surface);

// The guest's Java layer is about to swap, with its own context current.
//
// Some engines -- Marmalade's loader, every GLSurfaceView, anything that builds
// its EGL surface in Java -- never call eglCreateWindowSurface or eglSwapBuffers
// through the container, so Present() above never sees a frame and there is no
// window to redirect before the draw. The window is measured on the first
// presented frame, an offscreen target of that size is built, and the target is
// left bound across the swap: the next frame the application draws lands in it
// without the application ever binding a framebuffer, and the swap presents what
// the pass drew back into the window. Nothing is copied. The caller (GuestPresent)
// is reached from a call injected into the archive's dex, one per Java
// presentation.
//
// Everything happens on the thread that presents, in the context that thread has
// current. The context's version is read from the driver, because the container
// never saw it created; a 1.x context is refused, since its 2.0 entry points are
// empty dispatch slots.
void PresentNow();

// A GLSurfaceView has just made its new context current. EGL can hand out the
// address of one that is gone, and what was built there went with it.
void JavaContextCreated();

// A Java EGL call created, destroyed, or terminated a context.
void JavaContextChanged();

// The context is gone. The objects went with it, so forget them silently.
void Forget();

// A context was created for `client_version` (1 or 2). The version is taken
// from what the guest asked EGL for, because that is the only statement that
// cannot be wrong about the context the driver built: an OpenGL ES 1.x context
// has no shaders and no framebuffer objects in core, and every ES 2.0-only
// entry point of the driver is an empty dispatch slot in it. Calling one there
// does not fail, it jumps through null -- observed on the development phone as
// `signal 11 at host pc=0x0` out of glGetVertexAttribiv while the guest's own
// ES 1.x calls right next to it worked. So the pass is refused outright for
// anything below 2.0.
void ContextCreated(void* context, int client_version);
void ContextDestroyed(void* context);

// Bumped whenever an EGL context is created or gone, including Java contexts.
std::uint64_t ContextGeneration();

// The file this run records the guest's GL API into, so the library can say
// what an archive draws with before the user turns the setting on for it.
// One character is written once per API seen: '1' for 1.x, '2' for 2.0 and up,
// '3' when the run saw both. The file is cleared here, so a run that dies
// before it creates a context leaves no answer rather than the last one.
void ProbeFile(const char* path);

// The context the guest just made current on this thread. Its version decides
// whether the pass may touch GL at all; a context this module never saw created
// counts as 1.x and stays untouched. The decision is per thread and not per
// process: a loader can make a 1.x context current to probe the driver and then
// draw with a 2.0 one, and a single global version let the probe switch the
// pass off for the frames that were really presented.
void CurrentContext(void* context);

}  // namespace armbat::image
