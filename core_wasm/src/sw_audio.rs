use ruffle_core::backend::audio::{
    AudioBackend, AudioMixer, AudioMixerProxy, DecodeError, RegisterError, SoundHandle,
    SoundInstanceHandle, SoundStreamInfo, SoundTransform,
};
use ruffle_core::impl_audio_mixer_backend;
use ruffle_core::swf;

pub struct Ps4AudioBackend {
    mixer: AudioMixer,
}

impl Ps4AudioBackend {
    pub fn new() -> (Self, AudioMixerProxy) {
        let mixer = AudioMixer::new(2, 48000);
        let proxy = mixer.proxy();
        (Self { mixer }, proxy)
    }
}

impl AudioBackend for Ps4AudioBackend {
    impl_audio_mixer_backend!(mixer);

    fn play(&mut self) {}
    fn pause(&mut self) {}
}
