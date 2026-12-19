import SwiftUI
import AVFoundation

/// Zero-lag UIView backed directly by AVSampleBufferDisplayLayer.
final class VideoDisplayUIView: UIView {
    override class var layerClass: AnyClass {
        AVSampleBufferDisplayLayer.self
    }

    var displayLayer: AVSampleBufferDisplayLayer {
        layer as! AVSampleBufferDisplayLayer
    }

    override init(frame: CGRect) {
        super.init(frame: frame)
        backgroundColor = .black
        displayLayer.videoGravity = .resizeAspect
        displayLayer.backgroundColor = UIColor.black.cgColor
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }
}

struct DisplayLayerView: UIViewRepresentable {
    let connection: MirrorConnection
    let fillScreen: Bool

    func makeUIView(context: Context) -> VideoDisplayUIView {
        let view = VideoDisplayUIView()
        connection.attachDisplayLayer(view.displayLayer)
        return view
    }

    func updateUIView(_ uiView: VideoDisplayUIView, context: Context) {
        uiView.displayLayer.videoGravity = fillScreen ? .resizeAspectFill : .resizeAspect
    }
}
