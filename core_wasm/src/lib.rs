mod frame_cache;
mod sw_audio;
mod sw_render;

use ruffle_common::duration::FloatDuration;
use ruffle_core::backend::audio::AudioMixerProxy;
use ruffle_core::config::Letterbox;
use ruffle_core::events::{KeyDescriptor, LogicalKey, MouseButton, PhysicalKey, PlayerEvent};
use ruffle_core::tag_utils::SwfMovieData;
use ruffle_core::{Player, PlayerBuilder, StageScaleMode};
use std::alloc::{Layout, alloc, dealloc};
use std::sync::{Arc, Mutex};
use sw_audio::Ps4AudioBackend;
use sw_render::SwRenderBackend;

struct EngineState {
    player: Arc<Mutex<Player>>,
    fb: Arc<Mutex<Vec<u32>>>,
    audio_proxy: AudioMixerProxy,
    width: u32,
    height: u32,
    original_scale: Option<StageScaleMode>,
    last_avm_us: u32,
    last_ren_us: u32,
}

// WASM is single-threaded; host serializes all calls into the module.
unsafe impl Send for EngineState {}

static ENGINE: Mutex<Option<EngineState>> = Mutex::new(None);

#[unsafe(no_mangle)]
pub extern "C" fn ps4_alloc(size: usize) -> *mut u8 {
    if size == 0 {
        return std::ptr::null_mut();
    }
    unsafe { alloc(Layout::from_size_align_unchecked(size, 16)) }
}

#[unsafe(no_mangle)]
pub extern "C" fn ps4_free(ptr: *mut u8, size: usize) {
    if !ptr.is_null() && size > 0 {
        unsafe { dealloc(ptr, Layout::from_size_align_unchecked(size, 16)) }
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn ps4_swf_load(data_ptr: *const u8, data_len: usize, width: u32, height: u32) -> i32 {
    if data_ptr.is_null() || data_len == 0 || width == 0 || height == 0 {
        return -1;
    }
    let slice = unsafe { std::slice::from_raw_parts(data_ptr, data_len) };
    let movie = match SwfMovieData::from_data(slice, "file:///game.swf".into(), None, None) {
        Ok(m) => m,
        Err(_) => return -2,
    };

    let (renderer, fb) = SwRenderBackend::new(width, height);
    let (audio, audio_proxy) = Ps4AudioBackend::new();

    let player = PlayerBuilder::new()
        .with_renderer(renderer)
        .with_audio(audio)
        .with_movie(movie)
        .with_autoplay(true)
        .with_letterbox(Letterbox::On)
        .with_quality(ruffle_render::quality::StageQuality::Medium)
        .with_viewport_dimensions(width, height, 1.0)
        .build();

    let mut guard = ENGINE.lock().unwrap();
    *guard = Some(EngineState {
        player,
        fb,
        audio_proxy,
        width,
        height,
        original_scale: None,
        last_avm_us: 0,
        last_ren_us: 0,
    });
    0
}

#[unsafe(no_mangle)]
pub extern "C" fn ps4_swf_tick(dt_ms: f64) -> u32 {
    let mut guard = ENGINE.lock().unwrap();
    let Some(eng) = guard.as_mut() else { return 0 };
    let mut rendered = 0u32;
    let t0 = std::time::Instant::now();
    {
        let mut p = eng.player.lock().unwrap();
        p.tick(FloatDuration::from_millis(dt_ms));
        eng.last_avm_us = t0.elapsed().as_micros() as u32;
        if p.needs_render() {
            let t1 = std::time::Instant::now();
            p.render();
            eng.last_ren_us = t1.elapsed().as_micros() as u32;
            rendered = 1;
        } else {
            eng.last_ren_us = 0;
        }
    }
    rendered
}

#[unsafe(no_mangle)]
pub extern "C" fn ps4_swf_last_avm_us() -> u32 {
    ENGINE.lock().unwrap().as_ref().map_or(0, |e| e.last_avm_us)
}

#[unsafe(no_mangle)]
pub extern "C" fn ps4_swf_last_ren_us() -> u32 {
    ENGINE.lock().unwrap().as_ref().map_or(0, |e| e.last_ren_us)
}

#[unsafe(no_mangle)]
pub extern "C" fn ps4_swf_get_fb() -> *const u32 {
    let guard = ENGINE.lock().unwrap();
    match guard.as_ref() {
        Some(eng) => {
            // The host borrows this slice only until the next call into WASM.
            let fb = eng.fb.lock().unwrap();
            if fb.len() == eng.width as usize * eng.height as usize {
                fb.as_ptr()
            } else {
                std::ptr::null()
            }
        }
        None => std::ptr::null(),
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn ps4_swf_set_widescreen(enabled: u32) {
    let mut guard = ENGINE.lock().unwrap();
    let Some(eng) = guard.as_mut() else { return };
    let mut player = eng.player.lock().unwrap();
    if enabled != 0 {
        if eng.original_scale.is_none() {
            eng.original_scale = Some(player.scale_mode());
            player.set_forced_scale_mode(true);
            player.set_scale_mode(StageScaleMode::ExactFit);
        }
    } else if let Some(scale) = eng.original_scale.take() {
        player.set_forced_scale_mode(false);
        player.set_scale_mode(scale);
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn ps4_swf_get_width() -> u32 {
    ENGINE.lock().unwrap().as_ref().map_or(0, |e| e.width)
}

#[unsafe(no_mangle)]
pub extern "C" fn ps4_swf_get_height() -> u32 {
    ENGINE.lock().unwrap().as_ref().map_or(0, |e| e.height)
}

#[unsafe(no_mangle)]
pub extern "C" fn ps4_swf_mouse_move(x: f64, y: f64) {
    let guard = ENGINE.lock().unwrap();
    if let Some(eng) = guard.as_ref() {
        let mut p = eng.player.lock().unwrap();
        p.handle_event(PlayerEvent::MouseMove { x, y });
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn ps4_swf_mouse_button(x: f64, y: f64, btn: u32, down: u32) {
    let guard = ENGINE.lock().unwrap();
    if let Some(eng) = guard.as_ref() {
        let button = match btn {
            0 => MouseButton::Left,
            1 => MouseButton::Middle,
            _ => MouseButton::Right,
        };
        let ev = if down != 0 {
            PlayerEvent::MouseDown {
                x,
                y,
                button,
                index: None,
            }
        } else {
            PlayerEvent::MouseUp { x, y, button }
        };
        let mut p = eng.player.lock().unwrap();
        p.handle_event(ev);
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn ps4_swf_key(code: u32, down: u32) {
    let (phys, log) = match code {
        37 => (PhysicalKey::ArrowLeft, LogicalKey::Named(ruffle_core::events::NamedKey::ArrowLeft)),
        38 => (PhysicalKey::ArrowUp, LogicalKey::Named(ruffle_core::events::NamedKey::ArrowUp)),
        39 => (PhysicalKey::ArrowRight, LogicalKey::Named(ruffle_core::events::NamedKey::ArrowRight)),
        40 => (PhysicalKey::ArrowDown, LogicalKey::Named(ruffle_core::events::NamedKey::ArrowDown)),
        32 => (PhysicalKey::Space, LogicalKey::Character(' ')),
        13 => (PhysicalKey::Enter, LogicalKey::Named(ruffle_core::events::NamedKey::Enter)),
        27 => (PhysicalKey::Escape, LogicalKey::Named(ruffle_core::events::NamedKey::Escape)),
        65 => (PhysicalKey::KeyA, LogicalKey::Character('a')),
        68 => (PhysicalKey::KeyD, LogicalKey::Character('d')),
        87 => (PhysicalKey::KeyW, LogicalKey::Character('w')),
        83 => (PhysicalKey::KeyS, LogicalKey::Character('s')),
        69 => (PhysicalKey::KeyE, LogicalKey::Character('e')),
        70 => (PhysicalKey::KeyF, LogicalKey::Character('f')),
        _ => return,
    };
    let key = KeyDescriptor {
        physical_key: phys,
        logical_key: log,
        key_location: ruffle_core::events::KeyLocation::Standard,
    };
    let ev = if down != 0 {
        PlayerEvent::KeyDown { key }
    } else {
        PlayerEvent::KeyUp { key }
    };
    let guard = ENGINE.lock().unwrap();
    if let Some(eng) = guard.as_ref() {
        let mut p = eng.player.lock().unwrap();
        p.handle_event(ev);
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn ps4_swf_mix_audio(out_ptr: *mut i16, frames: u32) {
    if out_ptr.is_null() || frames == 0 {
        return;
    }
    let slice = unsafe { std::slice::from_raw_parts_mut(out_ptr, (frames as usize) * 2) };
    let mut guard = ENGINE.lock().unwrap();
    if let Some(eng) = guard.as_mut() {
        eng.audio_proxy.mix::<i16>(slice);
    } else {
        slice.fill(0);
    }
}
