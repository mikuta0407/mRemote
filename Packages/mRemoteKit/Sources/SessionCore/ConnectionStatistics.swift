import Foundation

/// How a live connection is doing, for the session menu: what it is and
/// the latest figures. Every value may be missing - a protocol reports what
/// it knows.
public struct ConnectionStatistics: Hashable, Sendable {
    /// "高パフォーマンス", "標準"…
    public var mode: String?
    /// How the connection is protected, in the protocol's words.
    public var security: String?
    public var videoCodec: String?
    public var framesPerSecond: Double?
    /// Received, bits per second.
    public var bitrate: Double?
    /// 0...1.
    public var packetLoss: Double?
    public var roundTripTime: Duration?
    public var decodeLatency: Duration?
    /// Something about the connection the user should know ("観察のみ").
    public var note: String?
    /// The size the picture arrives at.
    public var pixelSize: (width: Int, height: Int)? {
        get { pixelWidth.flatMap { w in pixelHeight.map { (w, $0) } } }
        set { pixelWidth = newValue?.width; pixelHeight = newValue?.height }
    }
    private var pixelWidth: Int?
    private var pixelHeight: Int?

    public init(
        mode: String? = nil, security: String? = nil, videoCodec: String? = nil,
        framesPerSecond: Double? = nil, bitrate: Double? = nil, packetLoss: Double? = nil,
        roundTripTime: Duration? = nil, decodeLatency: Duration? = nil
    ) {
        self.mode = mode
        self.security = security
        self.videoCodec = videoCodec
        self.framesPerSecond = framesPerSecond
        self.bitrate = bitrate
        self.packetLoss = packetLoss
        self.roundTripTime = roundTripTime
        self.decodeLatency = decodeLatency
    }
}

/// A session that can say how its connection is doing.
public protocol StatisticsReportingSession: RemoteSession {
    var connectionStatistics: ConnectionStatistics? { get }
}
