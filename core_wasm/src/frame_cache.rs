//! Reuse an unchanged frame, or the stable background below moving objects.
//! Compare actual handles and parameters. Holding last frame's handles prevents
//! address reuse, and texture uploads invalidate the entire comparison.
use ruffle_render::commands::{Command, CommandList, RenderBlendMode};
use std::sync::Arc;

#[derive(Default)]
pub(super) struct FrameCache {
    clear: Option<u32>,
    last: CommandList,
    prefix: usize,
    background: Vec<u32>,
}

fn same(a: &Command, b: &Command) -> bool {
    use Command::*;
    match (a, b) {
        (RenderShape { shape: a, transform: x }, RenderShape { shape: b, transform: y }) => {
            Arc::ptr_eq(&a.0, &b.0) && x == y
        }
        (
            RenderBitmap { bitmap: a, transform: x, region: r, .. },
            RenderBitmap { bitmap: b, transform: y, region: s, .. },
        ) => a == b && x == y && r == s,
        (RenderStage3D { bitmap: a, transform: x }, RenderStage3D { bitmap: b, transform: y }) => {
            Arc::ptr_eq(&a.0, &b.0) && x == y
        }
        (DrawRect { color: a, matrix: x }, DrawRect { color: b, matrix: y })
        | (DrawLine { color: a, matrix: x }, DrawLine { color: b, matrix: y })
        | (DrawLineRect { color: a, matrix: x }, DrawLineRect { color: b, matrix: y }) => a == b && x == y,
        (PushMask, PushMask)
        | (ActivateMask, ActivateMask)
        | (DeactivateMask, DeactivateMask)
        | (PopMask, PopMask) => true,
        (Blend(a, RenderBlendMode::Builtin(x)), Blend(b, RenderBlendMode::Builtin(y))) => {
            x == y
                && a.commands.len() == b.commands.len()
                && a.commands.iter().zip(&b.commands).all(|(a, b)| same(a, b))
        }
        _ => false,
    }
}

pub(super) enum Frame {
    Unchanged,
    Clear,
    Capture(CommandList),
    Restore,
}

impl FrameCache {
    pub fn invalidate(&mut self) {
        self.clear = None;
        self.prefix = 0;
        self.last.commands.clear();
    }

    pub fn prepare(&mut self, clear: u32, commands: &mut CommandList) -> Frame {
        let list = &mut commands.commands;
        let mut common = 0;
        let mut safe = 0;
        let mut pixels_only = true;
        if self.clear == Some(clear) {
            for (prev, next) in self.last.commands.iter().zip(list.iter()) {
                if !same(prev, next) {
                    break;
                }
                common += 1;
                // Never restore a partial stencil, even if a nested mask
                // appeared to finish before the first changed command.
                if matches!(next, Command::PushMask | Command::Blend(..)) {
                    pixels_only = false;
                }
                if pixels_only {
                    safe = common;
                }
            }
            if common == list.len() && common == self.last.commands.len() {
                return Frame::Unchanged;
            }
        }
        self.clear = Some(clear);
        self.last.commands.clone_from(list);
        if self.prefix > 0 && self.prefix <= safe {
            list.drain(..self.prefix);
            return Frame::Restore;
        }
        self.prefix = safe;
        if safe == 0 {
            return Frame::Clear;
        }
        let mut background = CommandList::new();
        background.commands.extend(list.drain(..safe));
        Frame::Capture(background)
    }

    pub fn restore(&self, fb: &mut [u32]) {
        fb.copy_from_slice(&self.background);
    }

    pub fn capture(&mut self, fb: &[u32]) {
        self.background.clear();
        self.background.extend_from_slice(fb);
    }
}
