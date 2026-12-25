use ruffle_render::backend::{
    BitmapCacheEntry, Context3D, Context3DProfile, PixelBenderOutput, PixelBenderTarget,
    RenderBackend, ShapeHandle, ShapeHandleImpl, ViewportDimensions,
};
use ruffle_render::bitmap::{
    Bitmap, BitmapFormat, BitmapHandle, BitmapHandleImpl, BitmapSource, PixelRegion, RgbaBufRead,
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

fn bitmap_to_rgba(bitmap: Bitmap<'_>) -> (u32, u32, Vec<u8>) {
    let w = bitmap.width();
    let h = bitmap.height();
    let mut out = vec![0u8; (w as usize) * (h as usize) * 4];
    match bitmap.format() {
        BitmapFormat::Rgba => {
            let src = bitmap.data();
            let n = out.len().min(src.len());
            out[..n].copy_from_slice(&src[..n]);
        }
        BitmapFormat::Rgb => {
            let src = bitmap.data();
            for i in 0..(w as usize * h as usize) {
                if i * 3 + 2 < src.len() {
                    out[i * 4] = src[i * 3];
                    out[i * 4 + 1] = src[i * 3 + 1];
                    out[i * 4 + 2] = src[i * 3 + 2];
                    out[i * 4 + 3] = 255;
                }
            }
        }
        _ => {
            let rgba = bitmap.to_rgba();
            let src = rgba.data();
            let n = out.len().min(src.len());
            out[..n].copy_from_slice(&src[..n]);
        }
    }
    (w, h, out)
}

#[inline]
fn is_identity_ct(ct: &ColorTransform) -> bool {
    ct.r_multiply.to_f32() == 1.0
        && ct.g_multiply.to_f32() == 1.0
        && ct.b_multiply.to_f32() == 1.0
        && ct.a_multiply.to_f32() == 1.0
        && ct.r_add == 0
        && ct.g_add == 0
        && ct.b_add == 0
        && ct.a_add == 0
}

#[inline]
fn apply_color_transform(r: u8, g: u8, b: u8, a: u8, ct: &ColorTransform) -> (u8, u8, u8, u8) {
    let rf = (r as f32 * ct.r_multiply.to_f32() + ct.r_add as f32).clamp(0.0, 255.0) as u8;
    let gf = (g as f32 * ct.g_multiply.to_f32() + ct.g_add as f32).clamp(0.0, 255.0) as u8;
    let bf = (b as f32 * ct.b_multiply.to_f32() + ct.b_add as f32).clamp(0.0, 255.0) as u8;
    let af = (a as f32 * ct.a_multiply.to_f32() + ct.a_add as f32).clamp(0.0, 255.0) as u8;
    (rf, gf, bf, af)
}

/// Pre-bake a 256-entry ARGB8888 LUT with ColorTransform applied.
/// Returns (lut, all_opaque).
fn build_gradient_lut(grad: &Gradient, ct: &ColorTransform) -> ([u32; 256], bool) {
    let mut lut = [0xFFFFFFFFu32; 256];
    let recs = &grad.records;
    if recs.is_empty() {
        return (lut, true);
    }
    let id_ct = is_identity_ct(ct);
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

fn sample_gradient(grad: &Gradient, u: f32, v: f32) -> (u8, u8, u8, u8) {
    let mut t = match grad.gradient_type {
        GradientType::Linear => u,
        GradientType::Radial => {
            let dx = u * 2.0 - 1.0;
            let dy = v * 2.0 - 1.0;
            (dx * dx + dy * dy).sqrt()
        }
        GradientType::Focal => {
            let f = grad.focal_point.to_f32().clamp(-0.98, 0.98);
            let dx = u * 2.0 - 1.0 - f;
            let dy = v * 2.0 - 1.0;
            (dx * dx + dy * dy).sqrt()
        }
    };
    t = match grad.repeat_mode {
        GradientSpread::Pad => t.clamp(0.0, 1.0),
        GradientSpread::Repeat => t.rem_euclid(1.0),
        GradientSpread::Reflect => {
            let r = t.rem_euclid(2.0);
            if r > 1.0 { 2.0 - r } else { r }
        }
    };
    let recs = &grad.records;
    if recs.is_empty() {
        return (255, 255, 255, 255);
    }
    let ratio = t * 255.0;
    if ratio <= recs[0].ratio as f32 {
        let c = recs[0].color;
        return (c.r, c.g, c.b, c.a);
    }
    for w in recs.windows(2) {
        let r0 = w[0].ratio as f32;
        let r1 = w[1].ratio as f32;
        if ratio <= r1 {
            let frac = if r1 > r0 { (ratio - r0) / (r1 - r0) } else { 0.0 };
            let c0 = w[0].color;
            let c1 = w[1].color;
            let lerp = |a: u8, b: u8| -> u8 { (a as f32 + (b as f32 - a as f32) * frac) as u8 };
            return (
                lerp(c0.r, c1.r),
                lerp(c0.g, c1.g),
                lerp(c0.b, c1.b),
                lerp(c0.a, c1.a),
            );
        }
    }
    let c = recs[recs.len() - 1].color;
    (c.r, c.g, c.b, c.a)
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
        if rgba.3 == 0 && matches!(mask_state, MaskState::Inactive | MaskState::Active) {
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
        let fast_opaque = mask_state == MaskState::Inactive
            && matches!(blend_mode, BlendMode::Normal)
            && rgba.3 == 255;
        let fast_alpha = mask_state == MaskState::Inactive
            && matches!(blend_mode, BlendMode::Normal)
            && rgba.3 > 0
            && rgba.3 < 255;
        let packed_opaque = 0xFF000000u32
            | ((rgba.0 as u32) << 16)
            | ((rgba.1 as u32) << 8)
            | (rgba.2 as u32);
        let sr = rgba.0 as u32;
        let sg = rgba.1 as u32;
        let sb = rgba.2 as u32;
        let sa = rgba.3 as u32;
        let inv_a = 255u32 - sa;
        let sr_a = sr * sa;
        let sg_a = sg * sa;
        let sb_a = sb * sa;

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
                    if fast_opaque {
                        fb[s0..=s1].fill(packed_opaque);
                    } else if fast_alpha {
                        for px in &mut fb[s0..=s1] {
                            let d = *px;
                            let dr = (d >> 16) & 0xFF;
                            let dg = (d >> 8) & 0xFF;
                            let db = d & 0xFF;
                            let or = (sr_a + dr * inv_a) >> 8;
                            let og = (sg_a + dg * inv_a) >> 8;
                            let ob = (sb_a + db * inv_a) >> 8;
                            *px = 0xFF000000 | (or << 16) | (og << 8) | ob;
                        }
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
    fn raster_tri_uv<F>(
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
        mut sample: F,
    ) where
        F: FnMut(f32, f32) -> (u8, u8, u8, u8),
    {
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
                        for px in &mut fb[s0..=s1] {
                            let (sr, sg, sb, sa) = sample(u, v);
                            if sa == 255 {
                                *px = 0xFF000000
                                    | ((sr as u32) << 16)
                                    | ((sg as u32) << 8)
                                    | (sb as u32);
                            } else if sa > 0 {
                                let d = *px;
                                let dr = (d >> 16) & 0xFF;
                                let dg = (d >> 8) & 0xFF;
                                let db = d & 0xFF;
                                let sa32 = sa as u32;
                                let ia = 255 - sa32;
                                let or = ((sr as u32) * sa32 + dr * ia) >> 8;
                                let og = ((sg as u32) * sa32 + dg * ia) >> 8;
                                let ob = ((sb as u32) * sa32 + db * ia) >> 8;
                                *px = 0xFF000000 | (or << 16) | (og << 8) | ob;
                            }
                            u += du_dx;
                            v += dv_dx;
                        }
                    } else {
                        for x in xl..=xr {
                            let (sr, sg, sb, sa) = sample(u, v);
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

        let sample_bm = |u: f32, v: f32| -> (u8, u8, u8, u8) {
            let tx = ((u * bw as f32) as i32).clamp(0, bw as i32 - 1) as usize;
            let ty = ((v * bh as f32) as i32).clamp(0, bh as i32 - 1) as usize;
            let i = (ty * bw as usize + tx) * 4;
            apply_color_transform(src[i], src[i + 1], src[i + 2], src[i + 3], &ct)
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
            sample_bm,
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
            sample_bm,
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
                        let rgba = apply_color_transform(a.color.r, a.color.g, a.color.b, a.color.a, ct);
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
                    let (lut, all_opaque) = build_gradient_lut(grad, ct);
                    let gtype = grad.gradient_type;
                    let rmode = grad.repeat_mode;
                    let focal = grad.focal_point.to_f32().clamp(-0.98, 0.98);
                    let fast_lin_pad = matches!(gtype, GradientType::Linear)
                        && matches!(rmode, GradientSpread::Pad)
                        && self.mask_state == MaskState::Inactive
                        && matches!(self.blend_mode, BlendMode::Normal);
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
                        if fast_lin_pad && all_opaque {
                            Self::raster_tri_uv(
                                &mut fb,
                                &mut self.stencil,
                                fw,
                                fh,
                                (p0.0, p0.1, uv0.0 * 255.0, 0.0),
                                (p1.0, p1.1, uv1.0 * 255.0, 0.0),
                                (p2.0, p2.1, uv2.0 * 255.0, 0.0),
                                self.mask_state,
                                self.mask_depth,
                                self.blend_mode,
                                |u255, _v| {
                                    let idx = (u255 as i32).clamp(0, 255) as usize;
                                    let c = lut[idx];
                                    (((c >> 16) & 0xFF) as u8, ((c >> 8) & 0xFF) as u8, (c & 0xFF) as u8, 255)
                                },
                            );
                        } else {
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
                                |u, v| {
                                    let mut t = match gtype {
                                        GradientType::Linear => u,
                                        GradientType::Radial => {
                                            let dx = u * 2.0 - 1.0;
                                            let dy = v * 2.0 - 1.0;
                                            (dx * dx + dy * dy).sqrt()
                                        }
                                        GradientType::Focal => {
                                            let dx = u * 2.0 - 1.0 - focal;
                                            let dy = v * 2.0 - 1.0;
                                            (dx * dx + dy * dy).sqrt()
                                        }
                                    };
                                    t = match rmode {
                                        GradientSpread::Pad => t.clamp(0.0, 1.0),
                                        GradientSpread::Repeat => t.rem_euclid(1.0),
                                        GradientSpread::Reflect => {
                                            let r = t.rem_euclid(2.0);
                                            if r > 1.0 { 2.0 - r } else { r }
                                        }
                                    };
                                    let idx = ((t * 255.0) as i32).clamp(0, 255) as usize;
                                    let c = lut[idx];
                                    (
                                        ((c >> 16) & 0xFF) as u8,
                                        ((c >> 8) & 0xFF) as u8,
                                        (c & 0xFF) as u8,
                                        ((c >> 24) & 0xFF) as u8,
                                    )
                                },
                            );
                        }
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
                    let repeating = bm_draw.is_repeating;
                    let id_ct = is_identity_ct(ct);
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
                            |u, v| {
                                let uu = if repeating { u.rem_euclid(1.0) } else { u.clamp(0.0, 1.0) };
                                let vv = if repeating { v.rem_euclid(1.0) } else { v.clamp(0.0, 1.0) };
                                let tx = ((uu * bw as f32) as i32).clamp(0, bw as i32 - 1) as usize;
                                let ty = ((vv * bh as f32) as i32).clamp(0, bh as i32 - 1) as usize;
                                let i = (ty * bw as usize + tx) * 4;
                                if id_ct {
                                    (src[i], src[i + 1], src[i + 2], src[i + 3])
                                } else {
                                    apply_color_transform(src[i], src[i + 1], src[i + 2], src[i + 3], ct)
                                }
                            },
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
        commands: CommandList,
        _cache_entries: Vec<BitmapCacheEntry>,
    ) {
        let col = 0xFF000000u32 | ((clear.r as u32) << 16) | ((clear.g as u32) << 8) | (clear.b as u32);
        {
            let mut fb = self.fb.lock().unwrap();
            fb.fill(col);
        }
        if self.stencil_dirty {
            self.stencil.fill(0);
            self.stencil_dirty = false;
        }
        self.mask_depth = 0;
        self.mask_state = MaskState::Inactive;
        self.blend_mode = BlendMode::Normal;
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
        let (width, height, rgba) = bitmap_to_rgba(bitmap);
        Ok(BitmapHandle(Arc::new(SwBitmap {
            width,
            height,
            rgba: Mutex::new(rgba),
        })))
    }

    fn update_texture(
        &mut self,
        handle: &BitmapHandle,
        bitmap: Bitmap<'_>,
        region: PixelRegion,
    ) -> Result<(), Error> {
        if let Some(bm) = as_sw_bitmap(handle) {
            let (sw, sh, src) = bitmap_to_rgba(bitmap);
            let mut dst = bm.rgba.lock().unwrap();
            let bw = bm.width as usize;
            let bh = bm.height as usize;
            let x0 = region.x_min as usize;
            let y0 = region.y_min as usize;
            for y in 0..(sh as usize) {
                if y0 + y >= bh {
                    break;
                }
                for x in 0..(sw as usize) {
                    if x0 + x >= bw {
                        break;
                    }
                    let si = (y * sw as usize + x) * 4;
                    let di = ((y0 + y) * bw + (x0 + x)) * 4;
                    dst[di..di + 4].copy_from_slice(&src[si..si + 4]);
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
