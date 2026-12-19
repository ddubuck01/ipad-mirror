import Foundation
import AVFoundation

/// Low-latency real-time PCM16 audio player using AVAudioEngine + AVAudioPlayerNode.
/// Automatically adapts to the Windows PC's WASAPI sample rate (e.g. 48kHz / 44.1kHz)
/// and caps queued buffers so audio never drifts behind mirrored video.
final class AudioStreamPlayer {
    private let queue = DispatchQueue(label: "ipadmirror.audio", qos: .userInteractive)
    private var engine: AVAudioEngine?
    private var playerNode: AVAudioPlayerNode?
    private var format: AVAudioFormat?
    private var currentSampleRate: Int = 0
    private var currentChannels: Int = 0
    private var pendingBuffers: Int = 0
    private var isMuted: Bool = false

    func setMuted(_ muted: Bool) {
        queue.async { [weak self] in
            guard let self else { return }
            self.isMuted = muted
            if muted {
                self.playerNode?.stop()
                self.pendingBuffers = 0
            }
        }
    }

    func stop() {
        queue.async { [weak self] in
            self?.teardownLocked()
        }
    }

    func enqueuePCM16(_ data: Data, sampleRate: Int, channels: Int) {
        guard sampleRate >= 8000, sampleRate <= 192000, (channels == 1 || channels == 2) else {
            return
        }
        let bytesPerFrame = channels * MemoryLayout<Int16>.size
        let frameCount = data.count / bytesPerFrame
        guard frameCount > 0 else { return }

        queue.async { [weak self] in
            guard let self, !self.isMuted else { return }

            // Anti-drift guard: cap queued audio to ~60-100ms so A/V stays tightly synced
            if self.pendingBuffers >= 6 {
                return
            }

            if self.engine == nil || self.currentSampleRate != sampleRate || self.currentChannels != channels {
                self.configureEngineLocked(sampleRate: sampleRate, channels: channels)
            }

            guard let engine = self.engine,
                  let player = self.playerNode,
                  let fmt = self.format else {
                return
            }

            if !engine.isRunning {
                do {
                    try engine.start()
                } catch {
                    return
                }
            }
            if !player.isPlaying {
                player.play()
            }

            guard let pcmBuffer = AVAudioPCMBuffer(pcmFormat: fmt, frameCapacity: AVAudioFrameCount(frameCount)),
                  let channelData = pcmBuffer.floatChannelData else {
                return
            }
            pcmBuffer.frameLength = AVAudioFrameCount(frameCount)

            let scale: Float = 1.0 / 32768.0
            data.withUnsafeBytes { raw in
                guard let base = raw.baseAddress else { return }
                let samples = base.assumingMemoryBound(to: Int16.self)
                if channels == 2 {
                    let left = channelData[0]
                    let right = channelData[1]
                    for i in 0..<frameCount {
                        left[i] = Float(Int16(littleEndian: samples[i * 2])) * scale
                        right[i] = Float(Int16(littleEndian: samples[i * 2 + 1])) * scale
                    }
                } else {
                    let mono = channelData[0]
                    for i in 0..<frameCount {
                        mono[i] = Float(Int16(littleEndian: samples[i])) * scale
                    }
                }
            }

            self.pendingBuffers += 1
            player.scheduleBuffer(pcmBuffer) { [weak self] in
                self?.queue.async {
                    guard let self else { return }
                    self.pendingBuffers = max(0, self.pendingBuffers - 1)
                }
            }
        }
    }

    private func configureEngineLocked(sampleRate: Int, channels: Int) {
        teardownLocked()

        do {
            let session = AVAudioSession.sharedInstance()
            try session.setCategory(.playback, mode: .default, options: [])
            try session.setPreferredSampleRate(Double(sampleRate))
            try session.setPreferredIOBufferDuration(0.010)
            try session.setActive(true)
        } catch {
            // Continue attempting engine start even if optional audio session hints fail
        }

        guard let fmt = AVAudioFormat(
            commonFormat: .pcmFormatFloat32,
            sampleRate: Double(sampleRate),
            channels: AVAudioChannelCount(channels),
            interleaved: false
        ) else {
            return
        }

        let newEngine = AVAudioEngine()
        let newPlayer = AVAudioPlayerNode()
        newEngine.attach(newPlayer)
        newEngine.connect(newPlayer, to: newEngine.mainMixerNode, format: fmt)

        do {
            try newEngine.start()
            newPlayer.play()
            self.engine = newEngine
            self.playerNode = newPlayer
            self.format = fmt
            self.currentSampleRate = sampleRate
            self.currentChannels = channels
            self.pendingBuffers = 0
        } catch {
            newEngine.stop()
        }
    }

    private func teardownLocked() {
        playerNode?.stop()
        engine?.stop()
        playerNode = nil
        engine = nil
        format = nil
        currentSampleRate = 0
        currentChannels = 0
        pendingBuffers = 0
    }
}
