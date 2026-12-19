import Foundation
import AVFoundation
import CoreMedia
import VideoToolbox

/// Parses H.264 Annex-B bitstreams from NVENC, extracts SPS/PPS parameter sets,
/// converts slice NAL units to AVCC length-prefixed format, and submits them directly
/// to AVSampleBufferDisplayLayer (backed by Apple VideoToolbox hardware decoding).
final class H264StreamDecoder {
    private weak var displayLayer: AVSampleBufferDisplayLayer?
    var onDecodeError: (() -> Void)?

    private var sps: Data?
    private var pps: Data?
    private var formatDescription: CMVideoFormatDescription?

    func attachDisplayLayer(_ layer: AVSampleBufferDisplayLayer) {
        DispatchQueue.main.async { [weak self] in
            self?.displayLayer = layer
        }
    }

    func reset() {
        sps = nil
        pps = nil
        formatDescription = nil
        DispatchQueue.main.async { [weak self] in
            guard let layer = self?.displayLayer else { return }
            if #available(iOS 17.0, *) {
                layer.sampleBufferRenderer.flush(removingDisplayedImage: true)
            } else {
                layer.flushAndRemoveImage()
            }
        }
    }

    func decodeAnnexBFrame(_ annexB: Data, timestampUs: UInt64, isKeyframe: Bool) {
        let nalUnits = splitAnnexBNALUnits(annexB)
        guard !nalUnits.isEmpty else { return }

        var paramsChanged = false
        var sliceNALs: [Data] = []
        sliceNALs.reserveCapacity(nalUnits.count)

        for nal in nalUnits {
            guard let firstByte = nal.first else { continue }
            let nalType = firstByte & 0x1F
            switch nalType {
            case 7: // SPS
                if sps != nal {
                    sps = nal
                    paramsChanged = true
                }
            case 8: // PPS
                if pps != nal {
                    pps = nal
                    paramsChanged = true
                }
            case 1, 5: // Non-IDR or IDR coded slice
                sliceNALs.append(nal)
            default:
                // AUD (9), SEI (6), etc. are not required by VideoToolbox
                break
            }
        }

        if paramsChanged || formatDescription == nil {
            rebuildFormatDescription()
        }

        guard let formatDesc = formatDescription, !sliceNALs.isEmpty else {
            return
        }

        // Convert Annex-B slices -> single AVCC buffer ([4-byte BE length][NAL]...)
        var totalSize = 0
        for nal in sliceNALs {
            totalSize += 4 + nal.count
        }

        var avcc = Data(capacity: totalSize)
        for nal in sliceNALs {
            var lengthBE = UInt32(nal.count).bigEndian
            withUnsafeBytes(of: &lengthBE) { avcc.append(contentsOf: $0) }
            avcc.append(nal)
        }

        enqueueSample(avccData: avcc, formatDescription: formatDesc, timestampUs: timestampUs, isKeyframe: isKeyframe)
    }

    private func rebuildFormatDescription() {
        guard let sps = sps, let pps = pps else { return }

        var newFormatDesc: CMVideoFormatDescription?
        let status: OSStatus = sps.withUnsafeBytes { spsBuf in
            pps.withUnsafeBytes { ppsBuf in
                guard let spsPtr = spsBuf.bindMemory(to: UInt8.self).baseAddress,
                      let ppsPtr = ppsBuf.bindMemory(to: UInt8.self).baseAddress else {
                    return kCMFormatDescriptionError_InvalidParameter
                }
                let pointers: [UnsafePointer<UInt8>] = [spsPtr, ppsPtr]
                let sizes: [Int] = [sps.count, pps.count]
                return CMVideoFormatDescriptionCreateFromH264ParameterSets(
                    allocator: kCFAllocatorDefault,
                    parameterSetCount: 2,
                    parameterSetPointers: pointers,
                    parameterSetSizes: sizes,
                    nalUnitHeaderLength: 4,
                    formatDescriptionOut: &newFormatDesc
                )
            }
        }

        if status == noErr, let desc = newFormatDesc {
            formatDescription = desc
        }
    }

    private func enqueueSample(
        avccData: Data,
        formatDescription: CMVideoFormatDescription,
        timestampUs: UInt64,
        isKeyframe: Bool
    ) {
        var blockBuffer: CMBlockBuffer?
        let allocStatus = CMBlockBufferCreateWithMemoryBlock(
            allocator: kCFAllocatorDefault,
            memoryBlock: nil,
            blockLength: avccData.count,
            blockAllocator: kCFAllocatorDefault,
            customBlockSource: nil,
            offsetToData: 0,
            dataLength: avccData.count,
            flags: 0,
            blockBufferOut: &blockBuffer
        )
        guard allocStatus == kCMBlockBufferNoErr, let block = blockBuffer else { return }

        let copyStatus = avccData.withUnsafeBytes { rawBuf -> OSStatus in
            guard let base = rawBuf.baseAddress else { return kCMBlockBufferBadPointerParameterErr }
            return CMBlockBufferReplaceDataBytes(
                with: base,
                blockBuffer: block,
                offsetIntoDestination: 0,
                dataLength: avccData.count
            )
        }
        guard copyStatus == kCMBlockBufferNoErr else { return }

        var timing = CMSampleTimingInfo(
            duration: .invalid,
            presentationTimeStamp: CMTime(value: Int64(timestampUs), timescale: 1_000_000),
            decodeTimeStamp: .invalid
        )
        var sampleSize = avccData.count
        var sampleBuffer: CMSampleBuffer?

        let sampleStatus = CMSampleBufferCreateReady(
            allocator: kCFAllocatorDefault,
            dataBuffer: block,
            formatDescription: formatDescription,
            sampleCount: 1,
            sampleTimingEntryCount: 1,
            sampleTimingArray: &timing,
            sampleSizeEntryCount: 1,
            sampleSizeArray: &sampleSize,
            sampleBufferOut: &sampleBuffer
        )
        guard sampleStatus == noErr, let sample = sampleBuffer else { return }

        // Force immediate zero-queue display via VideoToolbox hardware pipeline
        if let attachments = CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: true) {
            let dict = unsafeBitCast(CFArrayGetValueAtIndex(attachments, 0), to: CFMutableDictionary.self)
            CFDictionarySetValue(
                dict,
                Unmanaged.passUnretained(kCMSampleAttachmentKey_DisplayImmediately).toOpaque(),
                Unmanaged.passUnretained(kCFBooleanTrue).toOpaque()
            )
            if !isKeyframe {
                CFDictionarySetValue(
                    dict,
                    Unmanaged.passUnretained(kCMSampleAttachmentKey_NotSync).toOpaque(),
                    Unmanaged.passUnretained(kCFBooleanTrue).toOpaque()
                )
            }
        }

        DispatchQueue.main.async { [weak self] in
            guard let self, let layer = self.displayLayer else { return }
            if #available(iOS 17.0, *) {
                let renderer = layer.sampleBufferRenderer
                if renderer.status == .failed {
                    renderer.flush()
                    self.onDecodeError?()
                    return
                }
                if renderer.isReadyForMoreMediaData {
                    renderer.enqueue(sample)
                }
            } else {
                if layer.status == .failed {
                    layer.flush()
                    self.onDecodeError?()
                    return
                }
                if layer.isReadyForMoreMediaData {
                    layer.enqueue(sample)
                }
            }
        }
    }

    /// Splits an Annex-B byte buffer into raw NAL units (stripping 0x000001 / 0x00000001 start codes).
    private func splitAnnexBNALUnits(_ data: Data) -> [Data] {
        var units: [Data] = []
        let count = data.count
        guard count >= 4 else { return units }

        data.withUnsafeBytes { raw in
            guard let ptr = raw.bindMemory(to: UInt8.self).baseAddress else { return }
            var i = 0
            var currentStart: Int? = nil

            while i < count {
                var scLen = 0
                if i + 3 < count && ptr[i] == 0 && ptr[i + 1] == 0 && ptr[i + 2] == 0 && ptr[i + 3] == 1 {
                    scLen = 4
                } else if i + 2 < count && ptr[i] == 0 && ptr[i + 1] == 0 && ptr[i + 2] == 1 {
                    scLen = 3
                }

                if scLen > 0 {
                    if let start = currentStart, i > start {
                        units.append(Data(bytes: ptr + start, count: i - start))
                    }
                    i += scLen
                    currentStart = i
                } else {
                    i += 1
                }
            }

            if let start = currentStart, count > start {
                units.append(Data(bytes: ptr + start, count: count - start))
            }
        }
        return units
    }
}
