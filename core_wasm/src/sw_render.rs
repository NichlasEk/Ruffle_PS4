use crate::frame_cache::{Frame, FrameCache};
use ruffle_render::backend::{
    BitmapCacheEntry, Context3D, Context3DProfile, PixelBenderOutput, PixelBenderTarget,
    RenderBackend, ShapeHandle, ShapeHandleImpl, ViewportDimensions,
};
use ruffle_render::bitmap::{
    Bitmap, BitmapHandle, BitmapHandleImpl, BitmapSource, PixelRegion, RgbaBufRead,
    SyncHandle,
};
use ruffle_render::commands::{CommandHandler, CommandList, RenderBlendMode};
use ruffle_render::error::Error;
use ruffle_render::matrix::Matrix;
use ruffle_render::pixel_bender::{PixelBenderShader, PixelBenderShaderHandle};
use ruffle_render::pixel_bender_support::PixelBenderShaderArgument;
use ruffle_render::quality::StageQuality;
use ruffle_render::shape_utils::{DistilledShape, GradientType};
use ruffle_render::tessellator::{DrawType, Gradient, Mesh, ShapeTessellator};
use ruffle_render::transform::Transform;
use std::any::Any;
use std::borrow::Cow;
use std::num::NonZeroU32;
use std::sync::{Arc, Mutex};
use swf::{BlendMode, Color, ColorTransform, GradientSpread};

// These imports are synchronous native loops over already clipped scanlines.
// Only normal, unmasked spans take this path. The host checks both ranges.
#[link(wasm_import_module = "raster")]
unsafe extern "C" {
    fn solid(dst: *mut u32, count: usize, argb: u32);
    fn bitmap(dst: *mut u32, count: usize, rgba: *const u8, width: u32, height: u32,
              repeat: u32, tint: *const i16, u: f32, v: f32, du: f32, dv: f32);
    fn gradient(dst: *mut u32, count: usize, table: *const u32, radial: u32,
                u: f32, v: f32, du: f32, dv: f32);
}

enum Sampler<'a> {
    Bitmap { src: &'a [u8], width: u32, height: u32, repeat: bool, ct: &'a ColorTransform },
    LinearOpaque(&'a [u32; 256]), // u is already scaled to 0..255
    Gradient { lut: &'a [u32; 256], kind: GradientType, spread: GradientSpread, focal: f32 },
}

impl Sampler<'_> {
    #[inline]
    fn sample(&self, u: f32, v: f32) -> (u8, u8, u8, u8) {
        let c = match *self {
            Self::Bitmap { src, width, height, repeat, ct } => {
                let coord = |t: f32, n: u32| {
                    let t = if repeat { t - t.floor() } else { t };
                    ((t * n as f32) as u32).min(n - 1) as usize
                };
                let i = (coord(v, height) * width as usize + coord(u, width)) * 4;
                let [r, g, b, a] = src[i..i+4].try_into().unwrap();
                return if *ct == ColorTransform::IDENTITY {
                    (r, g, b, a)
                } else {
                    apply_color_transform(r, g, b, a, ct)
                };
            }
            Self::LinearOpaque(lut) => lut[(u as usize).min(255)],
            Self::Gradient { lut, kind, spread, focal } => {
                let t = match kind {
                    GradientType::Linear => u,
                    GradientType::Radial | GradientType::Focal => {
                        let dx = u * 2.0 - 1.0 - focal;
                        let dy = v * 2.0 - 1.0;
                        (dx * dx + dy * dy).sqrt()
                    }
                };
                let t = match spread {
                    GradientSpread::Pad => t.clamp(0.0, 1.0),
                    GradientSpread::Repeat => t.rem_euclid(1.0),
                    GradientSpread::Reflect => {
                        let r = t.rem_euclid(2.0);
                        if r > 1.0 { 2.0 - r } else { r }
                    }
                };
                lut[((t * 255.0) as usize).min(255)]
            }
        };
        ((c >> 16) as u8, (c >> 8) as u8, c as u8, (c >> 24) as u8)
    }

    fn draw(&self, dst: &mut [u32], mut u: f32, mut v: f32, du: f32, dv: f32) {
        let len = dst.len();
        let out = dst.as_mut_ptr();
        // SAFETY: the source and destination slices stay borrowed throughout
        // each call. No host function re-enters the player or grows memory.
        unsafe {
            match *self {
                Self::Bitmap { src, width, height, repeat, ct } => {
                    let channels;
                    let tint = if *ct == ColorTransform::IDENTITY {
                        std::ptr::null()
                    } else {
                        channels = [
                            ct.r_multiply.get(), ct.g_multiply.get(), ct.b_multiply.get(), ct.a_multiply.get(),
                            ct.r_add, ct.g_add, ct.b_add, ct.a_add,
                        ];
                        channels.as_ptr()
                    };
                    bitmap(out, len, src.as_ptr(), width, height, repeat as u32, tint, u, v, du, dv);
                    return;
                }
                Self::LinearOpaque(lut) => {
                    gradient(out, len, lut.as_ptr(), 0, u, v, du, dv);
                    return;
                }
                Self::Gradient { lut, kind: GradientType::Radial, spread: GradientSpread::Pad, .. } => {
                    gradient(out, len, lut.as_ptr(), 1, u, v, du, dv);
                    return;
                }
                _ => {}
            }
        }
        for pixel in dst {
            let (r, g, b, a) = self.sample(u, v);
            *pixel = blend_pixel(*pixel, r, g, b, a, BlendMode::Normal);
            u += du;
            v += dv;
        }
    }
}

#[derive(Debug)]
struct SwBitmap {
    width: u32,
    height: u32,
    /// Premultiplied RGBA8888 (r, g, b, a)
    rgba: Mutex<Vec<u8>>,
}

impl BitmapHandleImpl for SwBitmap {}

struct SwShape {
    mesh: Mesh,
    bitmaps: Vec<Option<BitmapHandle>>,
}

impl std::fmt::Debug for SwShape {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("SwShape")
            .field("draws", &self.mesh.draws.len())
            .finish()
    }
}

impl ShapeHandleImpl for SwShape {}

fn as_sw_bitmap(handle: &BitmapHandle) -> Option<&SwBitmap> {
    (handle.0.as_ref() as &dyn Any).downcast_ref::<SwBitmap>()
}

fn as_sw_shape(handle: &ShapeHandle) -> Option<&SwShape> {
    (handle.0.as_ref() as &dyn Any).downcast_ref::<SwShape>()
}

#[inline]
fn apply_color_transform(r: u8, g: u8, b: u8, a: u8, ct: &ColorTransform) -> (u8, u8, u8, u8) {
    let rf = (r as f32 * ct.r_multiply.to_f32() + ct.r_add as f32).clamp(0.0, 255.0) as u8;
    let gf = (g as f32 * ct.g_multiply.to_f32() + ct.g_add as f32).clamp(0.0, 255.0) as u8;
    let bf = (b as f32 * ct.b_multiply.to_f32() + ct.b_add as f32).clamp(0.0, 255.0) as u8;
    let af = (a as f32 * ct.a_multiply.to_f32() + ct.a_add as f32).clamp(0.0, 255.0) as u8;
    (rf, gf, bf, af)
}

// Keep a small, bounded set of tables shared by repeated instances. Only the
// stops and color transform affect the table, not the gradient matrix or spread.
struct GradientEntry {
    stops: Vec<swf::GradientRecord>,
    color: ColorTransform,
    table: [u32; 256],
    opaque: bool,
}

#[derive(Default)]
struct GradientCache {
    entries: Vec<GradientEntry>,
    next: usize,
}

impl GradientCache {
    fn lookup(&mut self, grad: &Gradient, ct: &ColorTransform) -> (&[u32; 256], bool) {
        const LIMIT: usize = 16;
        let slot = self.entries.iter()
            .position(|entry| entry.color == *ct && entry.stops == grad.records)
            .unwrap_or_else(|| {
                let (table, opaque) = build_gradient_lut(grad, ct);
                let entry = GradientEntry { stops: grad.records.clone(), color: *ct, table, opaque };
                let slot = self.next;
                if self.entries.len() < LIMIT {
                    self.entries.push(entry);
                } else {
                    self.entries[slot] = entry;
                }
                self.next = (slot + 1) % LIMIT;
                slot
            });
        let entry = &self.entries[slot];
        (&entry.table, entry.opaque)
    }
}

/// Pre-bake a 256-entry ARGB8888 LUT with ColorTransform applied.
/// Returns (lut, all_opaque).
fn build_gradient_lut(grad: &Gradient, ct: &ColorTransform) -> ([u32; 256], bool) {
    let mut lut = [0xFFFFFFFFu32; 256];
    let recs = &grad.records;
    if recs.is_empty() {
        return (lut, true);
    }
    let id_ct = *ct == ColorTransform::IDENTITY;
    let mut all_opaque = true;
    let mut seg = 0usize;
    let last = recs.len() - 1;
    for i in 0..256usize {
        let ratio = i as f32;
        while seg + 1 < recs.len() && ratio > recs[seg + 1].ratio as f32 {
            seg += 1;
        }
        let (r, g, b, a) = if ratio <= recs[0].ratio as f32 {
            let c = recs[0].color;
            (c.r, c.g, c.b, c.a)
        } else if seg >= last {
            let c = recs[last].color;
            (c.r, c.g, c.b, c.a)
        } else {
            let r0 = recs[seg].ratio as f32;
            let r1 = recs[seg + 1].ratio as f32;
            let frac = if r1 > r0 { (ratio - r0) / (r1 - r0) } else { 0.0 };
            let c0 = recs[seg].color;
            let c1 = recs[seg + 1].color;
            (
                (c0.r as f32 + (c1.r as f32 - c0.r as f32) * frac) as u8,
                (c0.g as f32 + (c1.g as f32 - c0.g as f32) * frac) as u8,
                (c0.b as f32 + (c1.b as f32 - c0.b as f32) * frac) as u8,
                (c0.a as f32 + (c1.a as f32 - c0.a as f32) * frac) as u8,
            )
        };
        let (fr, fg, fb, fa) = if id_ct {
            (r, g, b, a)
        } else {
            apply_color_transform(r, g, b, a, ct)
        };
        if fa != 255 {
            all_opaque = false;
        }
        lut[i] = ((fa as u32) << 24) | ((fr as u32) << 16) | ((fg as u32) << 8) | (fb as u32);
    }
    (lut, all_opaque)
}

#[inline]
fn blend_pixel(dst: u32, sr: u8, sg: u8, sb: u8, sa: u8, mode: BlendMode) -> u32 {
    if sa == 0 {
        return dst;
    }
    let dr = ((dst >> 16) & 0xFF) as u32;
    let dg = ((dst >> 8) & 0xFF) as u32;
    let db = (dst & 0xFF) as u32;
    let sr = sr as u32;
    let sg = sg as u32;
    let sb = sb as u32;
    let sa = sa as u32;

    let (or, og, ob) = match mode {
        BlendMode::Add => (
            (dr + ((sr * sa) >> 8)).min(255),
            (dg + ((sg * sa) >> 8)).min(255),
            (db + ((sb * sa) >> 8)).min(255),
        ),
        BlendMode::Subtract => (
            dr.saturating_sub((sr * sa) >> 8),
            dg.saturating_sub((sg * sa) >> 8),
            db.saturating_sub((sb * sa) >> 8),
        ),
        BlendMode::Multiply => {
            let mr = (dr * sr) >> 8;
            let mg = (dg * sg) >> 8;
            let mb = (db * sb) >> 8;
            let ia = 255 - sa;
            (
                (mr * sa + dr * ia) >> 8,
                (mg * sa + dg * ia) >> 8,
                (mb * sa + db * ia) >> 8,
            )
        }
        BlendMode::Screen => {
            let scr = 255 - (((255 - dr) * (255 - sr)) >> 8);
            let scg = 255 - (((255 - dg) * (255 - sg)) >> 8);
            let scb = 255 - (((255 - db) * (255 - sb)) >> 8);
            let ia = 255 - sa;
            (
                (scr * sa + dr * ia) >> 8,
                (scg * sa + dg * ia) >> 8,
                (scb * sa + db * ia) >> 8,
            )
        }
        _ => {
            if sa == 255 {
                (sr, sg, sb)
            } else {
                let ia = 255 - sa;
                (
                    (sr * sa + dr * ia) >> 8,
                    (sg * sa + dg * ia) >> 8,
                    (sb * sa + db * ia) >> 8,
                )
            }
        }
    };
    0xFF000000 | (or << 16) | (og << 8) | ob
}

#[inline]
fn edge_fn(ax: f32, ay: f32, bx: f32, by: f32, cx: f32, cy: f32) -> f32 {
    (cx - ax) * (by - ay) - (cy - ay) * (bx - ax)
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum MaskState {
    Inactive,
    Writing,
    Active,
    Clearing,
}

pub struct SwRenderBackend {
    dims: ViewportDimensions,
    fb: Arc<Mutex<Vec<u32>>>,
    stencil: Vec<u8>,
    stencil_dirty: bool,
    cache: FrameCache,
    gradients: GradientCache,
    mask_depth: u8,
    mask_state: MaskState,
    blend_mode: BlendMode,
    tessellator: ShapeTessellator,
    tmp_pts: Vec<(f32, f32)>,
}

impl SwRenderBackend {
    pub fn new(width: u32, height: u32) -> (Self, Arc<Mutex<Vec<u32>>>) {
        let fb = Arc::new(Mutex::new(vec![0xFF000000u32; (width as usize) * (height as usize)]));
        let dims = ViewportDimensions {
            width,
            height,
            scale_factor: 1.0,
        };
        let backend = Self {
            dims,
            fb: fb.clone(),
            stencil: vec![0u8; (width as usize) * (height as usize)],
            stencil_dirty: false,
            cache: FrameCache::default(),
            gradients: GradientCache::default(),
            mask_depth: 0,
            mask_state: MaskState::Inactive,
            blend_mode: BlendMode::Normal,
            tessellator: ShapeTessellator::new(),
            tmp_pts: Vec::with_capacity(256),
        };
        (backend, fb)
    }

    #[inline]
    fn write_pixel(
        fb: &mut [u32],
        stencil: &mut [u8],
        idx: usize,
        sr: u8,
        sg: u8,
        sb: u8,
        sa: u8,
        mask_state: MaskState,
        mask_depth: u8,
        blend_mode: BlendMode,
    ) {
        match mask_state {
            MaskState::Writing => {
                if sa > 0 && stencil[idx] == mask_depth - 1 {
                    stencil[idx] = mask_depth;
                }
            }
            MaskState::Clearing => {
                if sa > 0 && stencil[idx] >= mask_depth {
                    stencil[idx] = mask_depth - 1;
                }
            }
            MaskState::Active => {
                if stencil[idx] >= mask_depth {
                    fb[idx] = blend_pixel(fb[idx], sr, sg, sb, sa, blend_mode);
                }
            }
            MaskState::Inactive => {
                fb[idx] = blend_pixel(fb[idx], sr, sg, sb, sa, blend_mode);
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn raster_tri_solid(
        fb: &mut [u32],
        stencil: &mut [u8],
        fw: i32,
        fh: i32,
        mut p0: (f32, f32),
        mut p1: (f32, f32),
        p2: (f32, f32),
        rgba: (u8, u8, u8, u8),
        mask_state: MaskState,
        mask_depth: u8,
        blend_mode: BlendMode,
    ) {
        if rgba.3 == 0 {
            return;
        }
        let mut area = edge_fn(p0.0, p0.1, p1.0, p1.1, p2.0, p2.1);
        if area.abs() < 0.001 {
            return;
        }
        if area < 0.0 {
            std::mem::swap(&mut p0, &mut p1);
            area = -area;
        }
        let inv_area = 1.0 / area;
        let minx = (p0.0.min(p1.0).min(p2.0).floor() as i32).max(0);
        let maxx = (p0.0.max(p1.0).max(p2.0).ceil() as i32).min(fw - 1);
        let miny = (p0.1.min(p1.1).min(p2.1).floor() as i32).max(0);
        let maxy = (p0.1.max(p1.1).max(p2.1).ceil() as i32).min(fh - 1);
        if minx > maxx || miny > maxy {
            return;
        }

        let dw0_dx = (p2.1 - p1.1) * inv_area;
        let dw0_dy = (p1.0 - p2.0) * inv_area;
        let dw1_dx = (p0.1 - p2.1) * inv_area;
        let dw1_dy = (p2.0 - p0.0) * inv_area;
        let dw2_dx = (p1.1 - p0.1) * inv_area;
        let dw2_dy = (p0.0 - p1.0) * inv_area;

        let inv0 = if dw0_dx.abs() > 1e-12 { 1.0 / dw0_dx } else { 0.0 };
        let inv1 = if dw1_dx.abs() > 1e-12 { 1.0 / dw1_dx } else { 0.0 };
        let inv2 = if dw2_dx.abs() > 1e-12 { 1.0 / dw2_dx } else { 0.0 };

        let px0 = minx as f32 + 0.5;
        let py0 = miny as f32 + 0.5;
        let mut w0_row = edge_fn(p1.0, p1.1, p2.0, p2.1, px0, py0) * inv_area;
        let mut w1_row = edge_fn(p2.0, p2.1, p0.0, p0.1, px0, py0) * inv_area;
        let mut w2_row = edge_fn(p0.0, p0.1, p1.0, p1.1, px0, py0) * inv_area;

        let span_max = (maxx - minx) as f32;
        let normal = mask_state == MaskState::Inactive && matches!(blend_mode, BlendMode::Normal);
        let argb = u32::from_be_bytes([rgba.3, rgba.0, rgba.1, rgba.2]);

        for y in miny..=maxy {
            let mut fx0 = 0.0f32;
            let mut fx1 = span_max;
            let mut skip = false;
            if inv0 != 0.0 {
                let t = -w0_row * inv0;
                if dw0_dx > 0.0 { fx0 = fx0.max(t); } else { fx1 = fx1.min(t); }
            } else if w0_row < 0.0 { skip = true; }
            if !skip {
                if inv1 != 0.0 {
                    let t = -w1_row * inv1;
                    if dw1_dx > 0.0 { fx0 = fx0.max(t); } else { fx1 = fx1.min(t); }
                } else if w1_row < 0.0 { skip = true; }
            }
            if !skip {
                if inv2 != 0.0 {
                    let t = -w2_row * inv2;
                    if dw2_dx > 0.0 { fx0 = fx0.max(t); } else { fx1 = fx1.min(t); }
                } else if w2_row < 0.0 { skip = true; }
            }
            if !skip {
                let xl = (minx + fx0.ceil() as i32).max(minx);
                let xr = (minx + fx1.floor() as i32).min(maxx);
                if xl <= xr {
                    let row_base = (y as usize) * (fw as usize);
                    let s0 = row_base + xl as usize;
                    let s1 = row_base + xr as usize;
                    if normal && s1 - s0 >= 15 {
                        let span = &mut fb[s0..=s1];
                        // SAFETY: the clipped span is exclusively borrowed for the call.
                        unsafe { solid(span.as_mut_ptr(), span.len(), argb) };
                    } else if normal && rgba.3 == 255 {
                        fb[s0..=s1].fill(argb);
                    } else {
                        for x in xl..=xr {
                            Self::write_pixel(
                                fb,
                                stencil,
                                row_base + x as usize,
                                rgba.0,
                                rgba.1,
                                rgba.2,
                                rgba.3,
                                mask_state,
                                mask_depth,
                                blend_mode,
                            );
                        }
                    }
                }
            }
            w0_row += dw0_dy;
            w1_row += dw1_dy;
            w2_row += dw2_dy;
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn raster_tri_uv(
        fb: &mut [u32],
        stencil: &mut [u8],
        fw: i32,
        fh: i32,
        mut v0: (f32, f32, f32, f32),
        mut v1: (f32, f32, f32, f32),
        v2: (f32, f32, f32, f32),
        mask_state: MaskState,
        mask_depth: u8,
        blend_mode: BlendMode,
        sampler: &Sampler<'_>,
    ) {
        let mut area = edge_fn(v0.0, v0.1, v1.0, v1.1, v2.0, v2.1);
        if area.abs() < 0.001 {
            return;
        }
        if area < 0.0 {
            std::mem::swap(&mut v0, &mut v1);
            area = -area;
        }
        let inv_area = 1.0 / area;
        let minx = (v0.0.min(v1.0).min(v2.0).floor() as i32).max(0);
        let maxx = (v0.0.max(v1.0).max(v2.0).ceil() as i32).min(fw - 1);
        let miny = (v0.1.min(v1.1).min(v2.1).floor() as i32).max(0);
        let maxy = (v0.1.max(v1.1).max(v2.1).ceil() as i32).min(fh - 1);
        if minx > maxx || miny > maxy {
            return;
        }

        let dw0_dx = (v2.1 - v1.1) * inv_area;
        let dw0_dy = (v1.0 - v2.0) * inv_area;
        let dw1_dx = (v0.1 - v2.1) * inv_area;
        let dw1_dy = (v2.0 - v0.0) * inv_area;
        let dw2_dx = (v1.1 - v0.1) * inv_area;
        let dw2_dy = (v0.0 - v1.0) * inv_area;

        let du_dx = v0.2 * dw0_dx + v1.2 * dw1_dx + v2.2 * dw2_dx;
        let du_dy = v0.2 * dw0_dy + v1.2 * dw1_dy + v2.2 * dw2_dy;
        let dv_dx = v0.3 * dw0_dx + v1.3 * dw1_dx + v2.3 * dw2_dx;
        let dv_dy = v0.3 * dw0_dy + v1.3 * dw1_dy + v2.3 * dw2_dy;

        let inv0 = if dw0_dx.abs() > 1e-12 { 1.0 / dw0_dx } else { 0.0 };
        let inv1 = if dw1_dx.abs() > 1e-12 { 1.0 / dw1_dx } else { 0.0 };
        let inv2 = if dw2_dx.abs() > 1e-12 { 1.0 / dw2_dx } else { 0.0 };

        let px0 = minx as f32 + 0.5;
        let py0 = miny as f32 + 0.5;
        let mut w0_row = edge_fn(v1.0, v1.1, v2.0, v2.1, px0, py0) * inv_area;
        let mut w1_row = edge_fn(v2.0, v2.1, v0.0, v0.1, px0, py0) * inv_area;
        let mut w2_row = edge_fn(v0.0, v0.1, v1.0, v1.1, px0, py0) * inv_area;
        let mut u_row = v0.2 * w0_row + v1.2 * w1_row + v2.2 * w2_row;
        let mut v_row = v0.3 * w0_row + v1.3 * w1_row + v2.3 * w2_row;

        let span_max = (maxx - minx) as f32;
        for y in miny..=maxy {
            let mut fx0 = 0.0f32;
            let mut fx1 = span_max;
            let mut skip = false;
            if inv0 != 0.0 {
                let t = -w0_row * inv0;
                if dw0_dx > 0.0 { fx0 = fx0.max(t); } else { fx1 = fx1.min(t); }
            } else if w0_row < 0.0 { skip = true; }
            if !skip {
                if inv1 != 0.0 {
                    let t = -w1_row * inv1;
                    if dw1_dx > 0.0 { fx0 = fx0.max(t); } else { fx1 = fx1.min(t); }
                } else if w1_row < 0.0 { skip = true; }
            }
            if !skip {
                if inv2 != 0.0 {
                    let t = -w2_row * inv2;
                    if dw2_dx > 0.0 { fx0 = fx0.max(t); } else { fx1 = fx1.min(t); }
                } else if w2_row < 0.0 { skip = true; }
            }
            if !skip {
                let xl = (minx + fx0.ceil() as i32).max(minx);
                let xr = (minx + fx1.floor() as i32).min(maxx);
                if xl <= xr {
                    let dx0 = (xl - minx) as f32;
                    let mut u = u_row + dx0 * du_dx;
                    let mut v = v_row + dx0 * dv_dx;
                    let row_base = (y as usize) * (fw as usize);
                    if mask_state == MaskState::Inactive && matches!(blend_mode, BlendMode::Normal) {
                        let s0 = row_base + xl as usize;
                        let s1 = row_base + xr as usize;
                        sampler.draw(&mut fb[s0..=s1], u, v, du_dx, dv_dx);
                    } else {
                        for x in xl..=xr {
                            let (sr, sg, sb, sa) = sampler.sample(u, v);
                            Self::write_pixel(
                                fb,
                                stencil,
                                row_base + x as usize,
                                sr,
                                sg,
                                sb,
                                sa,
                                mask_state,
                                mask_depth,
                                blend_mode,
                            );
                            u += du_dx;
                            v += dv_dx;
                        }
                    }
                }
            }
            w0_row += dw0_dy;
            w1_row += dw1_dy;
            w2_row += dw2_dy;
            u_row += du_dy;
            v_row += dv_dy;
        }
    }

    #[inline]
    fn transform_pt(m: &Matrix, x: f32, y: f32) -> (f32, f32) {
        let sx = m.a * x + m.c * y + m.tx.to_pixels() as f32;
        let sy = m.b * x + m.d * y + m.ty.to_pixels() as f32;
        (sx, sy)
    }

    #[inline]
    fn uv_from_mat(gm: &[[f32; 3]; 3], x: f32, y: f32) -> (f32, f32) {
        let u = gm[0][0] * x + gm[1][0] * y + gm[2][0];
        let v = gm[0][1] * x + gm[1][1] * y + gm[2][1];
        (u, v)
    }
}

impl CommandHandler for SwRenderBackend {
    fn render_bitmap(
        &mut self,
        bitmap: BitmapHandle,
        transform: Transform,
        _smoothing: bool,
        _pixel_snapping: ruffle_render::bitmap::PixelSnapping,
        region: PixelRegion,
    ) {
        let Some(bm) = as_sw_bitmap(&bitmap) else {
            return;
        };
        let bw = bm.width;
        let bh = bm.height;
        if bw == 0 || bh == 0 {
            return;
        }
        let rgba_guard = bm.rgba.lock().unwrap();
        let src = rgba_guard.as_slice();
        let rx = region.x_min as f32;
        let ry = region.y_min as f32;
        let rw = (region.x_max - region.x_min) as f32;
        let rh = (region.y_max - region.y_min) as f32;

        let u0 = rx / bw as f32;
        let v0 = ry / bh as f32;
        let u1 = (rx + rw) / bw as f32;
        let v1 = (ry + rh) / bh as f32;

        let p00 = Self::transform_pt(&transform.matrix, 0.0, 0.0);
        let p10 = Self::transform_pt(&transform.matrix, rw, 0.0);
        let p11 = Self::transform_pt(&transform.matrix, rw, rh);
        let p01 = Self::transform_pt(&transform.matrix, 0.0, rh);

        let fw = self.dims.width as i32;
        let fh = self.dims.height as i32;
        let ct = transform.color_transform;
        let mut fb = self.fb.lock().unwrap();

        let sampler = Sampler::Bitmap {
            src, width: bw, height: bh, repeat: false, ct: &ct,
        };
        Self::raster_tri_uv(
            &mut fb,
            &mut self.stencil,
            fw,
            fh,
            (p00.0, p00.1, u0, v0),
            (p10.0, p10.1, u1, v0),
            (p11.0, p11.1, u1, v1),
            self.mask_state,
            self.mask_depth,
            self.blend_mode,
            &sampler,
        );
        Self::raster_tri_uv(
            &mut fb,
            &mut self.stencil,
            fw,
            fh,
            (p00.0, p00.1, u0, v0),
            (p11.0, p11.1, u1, v1),
            (p01.0, p01.1, u0, v1),
            self.mask_state,
            self.mask_depth,
            self.blend_mode,
            &sampler,
        );
    }

    fn render_stage3d(&mut self, bitmap: BitmapHandle, transform: Transform) {
        let Some(bm) = as_sw_bitmap(&bitmap) else {
            return;
        };
        let region = PixelRegion::for_whole_size(bm.width, bm.height);
        self.render_bitmap(
            bitmap,
            transform,
            false,
            ruffle_render::bitmap::PixelSnapping::Never,
            region,
        );
    }

    fn render_shape(&mut self, shape: ShapeHandle, transform: Transform) {
        let Some(sh) = as_sw_shape(&shape) else {
            return;
        };
        let fw = self.dims.width as i32;
        let fh = self.dims.height as i32;
        let m = &transform.matrix;
        let ct = &transform.color_transform;
        let mut fb = self.fb.lock().unwrap();

        for (draw_idx, draw) in sh.mesh.draws.iter().enumerate() {
            let verts = &draw.vertices;
            let idxs = &draw.indices;
            self.tmp_pts.clear();
            self.tmp_pts.reserve(verts.len());
            for v in verts {
                self.tmp_pts.push(Self::transform_pt(m, v.x, v.y));
            }
            let pts = &self.tmp_pts;
            match &draw.draw_type {
                DrawType::Color => {
                    for tri in idxs.chunks_exact(3) {
                        let i0 = tri[0] as usize;
                        let i1 = tri[1] as usize;
                        let i2 = tri[2] as usize;
                        let a = &verts[i0];
                        let rgba = if *ct == ColorTransform::IDENTITY {
                            (a.color.r, a.color.g, a.color.b, a.color.a)
                        } else {
                            apply_color_transform(a.color.r, a.color.g, a.color.b, a.color.a, ct)
                        };
                        Self::raster_tri_solid(
                            &mut fb,
                            &mut self.stencil,
                            fw,
                            fh,
                            pts[i0],
                            pts[i1],
                            pts[i2],
                            rgba,
                            self.mask_state,
                            self.mask_depth,
                            self.blend_mode,
                        );
                    }
                }
                DrawType::Gradient { matrix: gm, gradient } => {
                    let grad = &sh.mesh.gradients[*gradient];
                    let (lut, all_opaque) = self.gradients.lookup(grad, ct);
                    let gtype = grad.gradient_type;
                    let rmode = grad.repeat_mode;
                    let fast = all_opaque && matches!(gtype, GradientType::Linear)
                        && matches!(rmode, GradientSpread::Pad)
                        && self.mask_state == MaskState::Inactive
                        && matches!(self.blend_mode, BlendMode::Normal);
                    let sampler = if fast {
                        Sampler::LinearOpaque(lut)
                    } else {
                        Sampler::Gradient {
                            lut, kind: gtype, spread: rmode,
                            focal: if matches!(gtype, GradientType::Focal) {
                                grad.focal_point.to_f32().clamp(-0.98, 0.98)
                            } else { 0.0 },
                        }
                    };
                    let vertex = |p: (f32, f32), uv: (f32, f32)| {
                        if fast { (p.0, p.1, uv.0 * 255.0, 0.0) }
                        else { (p.0, p.1, uv.0, uv.1) }
                    };
                    for tri in idxs.chunks_exact(3) {
                        let i0 = tri[0] as usize;
                        let i1 = tri[1] as usize;
                        let i2 = tri[2] as usize;
                        let a = &verts[i0];
                        let b = &verts[i1];
                        let c = &verts[i2];
                        let p0 = pts[i0];
                        let p1 = pts[i1];
                        let p2 = pts[i2];
                        let uv0 = Self::uv_from_mat(gm, a.x, a.y);
                        let uv1 = Self::uv_from_mat(gm, b.x, b.y);
                        let uv2 = Self::uv_from_mat(gm, c.x, c.y);
                        Self::raster_tri_uv(
                            &mut fb, &mut self.stencil, fw, fh,
                            vertex(p0, uv0), vertex(p1, uv1), vertex(p2, uv2),
                            self.mask_state, self.mask_depth, self.blend_mode, &sampler,
                        );
                    }
                }
                DrawType::Bitmap(bm_draw) => {
                    let Some(Some(bm_handle)) = sh.bitmaps.get(draw_idx) else {
                        continue;
                    };
                    let Some(bm) = as_sw_bitmap(bm_handle) else {
                        continue;
                    };
                    let bw = bm.width;
                    let bh = bm.height;
                    if bw == 0 || bh == 0 {
                        continue;
                    }
                    let rgba_guard = bm.rgba.lock().unwrap();
                    let src = rgba_guard.as_slice();
                    let gm = &bm_draw.matrix;
                    let sampler = Sampler::Bitmap {
                        src, width: bw, height: bh, repeat: bm_draw.is_repeating, ct,
                    };
                    for tri in idxs.chunks_exact(3) {
                        let i0 = tri[0] as usize;
                        let i1 = tri[1] as usize;
                        let i2 = tri[2] as usize;
                        let a = &verts[i0];
                        let b = &verts[i1];
                        let c = &verts[i2];
                        let p0 = pts[i0];
                        let p1 = pts[i1];
                        let p2 = pts[i2];
                        let uv0 = Self::uv_from_mat(gm, a.x, a.y);
                        let uv1 = Self::uv_from_mat(gm, b.x, b.y);
                        let uv2 = Self::uv_from_mat(gm, c.x, c.y);
                        Self::raster_tri_uv(
                            &mut fb,
                            &mut self.stencil,
                            fw,
                            fh,
                            (p0.0, p0.1, uv0.0, uv0.1),
                            (p1.0, p1.1, uv1.0, uv1.1),
                            (p2.0, p2.1, uv2.0, uv2.1),
                            self.mask_state,
                            self.mask_depth,
                            self.blend_mode,
                            &sampler,
                        );
                    }
                }
            }
        }
    }

    fn render_alpha_mask(&mut self, maskee_commands: CommandList, _mask_commands: CommandList) {
        maskee_commands.execute(self);
    }

    fn draw_rect(&mut self, color: Color, matrix: Matrix) {
        let p00 = Self::transform_pt(&matrix, 0.0, 0.0);
        let p10 = Self::transform_pt(&matrix, 1.0, 0.0);
        let p11 = Self::transform_pt(&matrix, 1.0, 1.0);
        let p01 = Self::transform_pt(&matrix, 0.0, 1.0);
        let fw = self.dims.width as i32;
        let fh = self.dims.height as i32;
        let rgba = (color.r, color.g, color.b, color.a);
        let mut fb = self.fb.lock().unwrap();
        Self::raster_tri_solid(&mut fb, &mut self.stencil, fw, fh, p00, p10, p11, rgba, self.mask_state, self.mask_depth, self.blend_mode);
        Self::raster_tri_solid(&mut fb, &mut self.stencil, fw, fh, p00, p11, p01, rgba, self.mask_state, self.mask_depth, self.blend_mode);
    }

    fn draw_line(&mut self, color: Color, matrix: Matrix) {
        let p0 = Self::transform_pt(&matrix, 0.0, 0.0);
        let p1 = Self::transform_pt(&matrix, 1.0, 0.0);
        let fw = self.dims.width as i32;
        let fh = self.dims.height as i32;
        let mut fb = self.fb.lock().unwrap();
        let steps = ((p1.0 - p0.0).abs().max((p1.1 - p0.1).abs()).ceil() as i32).max(1);
        for s in 0..=steps {
            let t = s as f32 / steps as f32;
            let x = (p0.0 + (p1.0 - p0.0) * t) as i32;
            let y = (p0.1 + (p1.1 - p0.1) * t) as i32;
            if x >= 0 && x < fw && y >= 0 && y < fh {
                let idx = (y as usize) * (fw as usize) + x as usize;
                Self::write_pixel(&mut fb, &mut self.stencil, idx, color.r, color.g, color.b, color.a, self.mask_state, self.mask_depth, self.blend_mode);
            }
        }
    }

    fn draw_line_rect(&mut self, color: Color, matrix: Matrix) {
        self.draw_rect(color, matrix);
    }

    fn push_mask(&mut self) {
        self.stencil_dirty = true;
        self.mask_depth = self.mask_depth.saturating_add(1);
        self.mask_state = MaskState::Writing;
    }

    fn activate_mask(&mut self) {
        self.mask_state = if self.mask_depth > 0 { MaskState::Active } else { MaskState::Inactive };
    }

    fn deactivate_mask(&mut self) {
        self.mask_state = MaskState::Clearing;
    }

    fn pop_mask(&mut self) {
        self.mask_depth = self.mask_depth.saturating_sub(1);
        self.mask_state = if self.mask_depth > 0 { MaskState::Active } else { MaskState::Inactive };
    }

    fn blend(&mut self, commands: CommandList, blend_mode: RenderBlendMode) {
        let prev = self.blend_mode;
        if let RenderBlendMode::Builtin(m) = blend_mode {
            self.blend_mode = m;
        }
        commands.execute(self);
        self.blend_mode = prev;
    }
}

impl RenderBackend for SwRenderBackend {
    fn viewport_dimensions(&self) -> ViewportDimensions {
        self.dims
    }

    fn set_viewport_dimensions(&mut self, dimensions: ViewportDimensions) {
        self.cache.invalidate();
        self.dims = dimensions;
        let n = (dimensions.width as usize) * (dimensions.height as usize);
        let mut fb = self.fb.lock().unwrap();
        if fb.len() != n {
            fb.resize(n, 0xFF000000);
        }
        if self.stencil.len() != n {
            self.stencil.resize(n, 0);
        }
    }

    fn register_shape(
        &mut self,
        shape: DistilledShape,
        bitmap_source: &dyn BitmapSource,
    ) -> ShapeHandle {
        let mesh = self.tessellator.tessellate_shape(shape, bitmap_source);
        let mut bitmaps = Vec::with_capacity(mesh.draws.len());
        for draw in &mesh.draws {
            if let DrawType::Bitmap(bm) = &draw.draw_type {
                let handle = bitmap_source.bitmap_handle(bm.bitmap_id, self);
                bitmaps.push(handle);
            } else {
                bitmaps.push(None);
            }
        }
        ShapeHandle(Arc::new(SwShape { mesh, bitmaps }))
    }

    fn render_offscreen(
        &mut self,
        _handle: BitmapHandle,
        _commands: CommandList,
        _quality: StageQuality,
        _bounds: PixelRegion,
    ) -> Option<Box<dyn SyncHandle>> {
        None
    }

    fn submit_frame(
        &mut self,
        clear: Color,
        mut commands: CommandList,
        _cache_entries: Vec<BitmapCacheEntry>,
    ) {
        let col = 0xFF000000u32 | ((clear.r as u32) << 16) | ((clear.g as u32) << 8) | (clear.b as u32);
        let frame = self.cache.prepare(col, &mut commands);
        match frame {
            Frame::Unchanged => return,
            Frame::Restore => self.cache.restore(&mut self.fb.lock().unwrap()),
            _ => {
                let mut fb = self.fb.lock().unwrap();
                // SAFETY: the framebuffer is exclusively locked for this synchronous fill.
                unsafe { solid(fb.as_mut_ptr(), fb.len(), col) };
            }
        }
        if self.stencil_dirty {
            self.stencil.fill(0);
            self.stencil_dirty = false;
        }
        self.mask_depth = 0;
        self.mask_state = MaskState::Inactive;
        self.blend_mode = BlendMode::Normal;
        if let Frame::Capture(background) = frame {
            background.execute(self);
            self.cache.capture(&self.fb.lock().unwrap());
        }
        commands.execute(self);
    }

    fn create_empty_texture(
        &mut self,
        width: NonZeroU32,
        height: NonZeroU32,
    ) -> Result<BitmapHandle, Error> {
        let w = width.get();
        let h = height.get();
        Ok(BitmapHandle(Arc::new(SwBitmap {
            width: w,
            height: h,
            rgba: Mutex::new(vec![0u8; (w as usize) * (h as usize) * 4]),
        })))
    }

    fn register_bitmap(&mut self, bitmap: Bitmap<'_>) -> Result<BitmapHandle, Error> {
        Ok(BitmapHandle(Arc::new(SwBitmap {
            width: bitmap.width(),
            height: bitmap.height(),
            rgba: Mutex::new(bitmap.to_rgba().into_buf().into_owned()),
        })))
    }

    fn update_texture(
        &mut self,
        handle: &BitmapHandle,
        bitmap: Bitmap<'_>,
        region: PixelRegion,
    ) -> Result<(), Error> {
        if let Some(bm) = as_sw_bitmap(handle) {
            self.cache.invalidate();
            let bitmap = bitmap.to_rgba();
            let src = bitmap.data();
            let stride = bitmap.width() as usize * 4;
            let mut dst = bm.rgba.lock().unwrap();
            let rows = bitmap.height().min(bm.height.saturating_sub(region.y_min));
            let bytes = bitmap.width().min(bm.width.saturating_sub(region.x_min)) as usize * 4;
            if bytes > 0 {
                for y in 0..rows as usize {
                    let si = y * stride;
                    let di = ((region.y_min as usize + y) * bm.width as usize + region.x_min as usize) * 4;
                    dst[di..di + bytes].copy_from_slice(&src[si..si + bytes]);
                }
            }
        }
        Ok(())
    }

    fn create_context3d(&mut self, _profile: Context3DProfile) -> Result<Box<dyn Context3D>, Error> {
        Err(Error::Unimplemented("createContext3D".into()))
    }

    fn debug_info(&self) -> Cow<'static, str> {
        Cow::Borrowed("Renderer: Ruffle_PS4 SW")
    }

    fn name(&self) -> &'static str {
        "ps4_sw"
    }

    fn set_quality(&mut self, _quality: StageQuality) {}

    fn compile_pixelbender_shader(
        &mut self,
        _shader: PixelBenderShader,
    ) -> Result<PixelBenderShaderHandle, Error> {
        Err(Error::Unimplemented("PixelBender".into()))
    }

    fn run_pixelbender_shader(
        &mut self,
        _shader: PixelBenderShaderHandle,
        _arguments: &[PixelBenderShaderArgument],
        _target: &PixelBenderTarget,
    ) -> Result<PixelBenderOutput, Error> {
        Err(Error::Unimplemented("PixelBender".into()))
    }

    fn resolve_sync_handle(
        &mut self,
        _handle: Box<dyn SyncHandle>,
        _with_rgba: RgbaBufRead,
    ) -> Result<(), Error> {
        Err(Error::Unimplemented("SyncHandle".into()))
    }
}
