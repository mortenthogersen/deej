package deej

import (
	"context"
	"errors"
	"fmt"
	"net"
	"net/http"
	"sync"
	"time"

	"github.com/gorilla/websocket"
	"github.com/miekg/dns"
	"go.uber.org/zap"
	"golang.org/x/net/ipv4"
)

// WebsocketIO provides a deej-aware abstraction layer to managing websocket connections
// from ESPs on the local network, as an alternative to serial I/O
type WebsocketIO struct {
	deej   *Deej
	logger *zap.SugaredLogger

	port int

	running     bool
	stopChannel chan bool

	server       *http.Server
	mdnsResponder *mdnsResponder

	clients     map[*websocket.Conn]struct{}
	clientsLock sync.Mutex

	// whether the server was ever started - prevents a config reload from
	// starting the server in input modes that don't use websockets
	startedOnce bool

	// slider move event consumers, fed by every connection's parser
	sliderMoveConsumers []chan SliderMoveEvent
	consumersLock       sync.Mutex
}

var websocketUpgrader = websocket.Upgrader{
	// a LAN device connecting to deej.local has no origin to verify
	CheckOrigin: func(r *http.Request) bool { return true },
}

// NewWebsocketIO creates a WebsocketIO instance that uses the provided deej
// instance's connection info to establish communications with ESP devices
func NewWebsocketIO(deej *Deej, logger *zap.SugaredLogger) (*WebsocketIO, error) {
	logger = logger.Named("websocket")

	ws := &WebsocketIO{
		deej:                deej,
		logger:              logger,
		stopChannel:         make(chan bool),
		clients:             map[*websocket.Conn]struct{}{},
		sliderMoveConsumers: []chan SliderMoveEvent{},
	}

	logger.Debug("Created websocket i/o instance")

	// respond to config changes
	ws.setupOnConfigReload()

	return ws, nil
}

// Start begins listening for websocket connections and advertises
// the server over mDNS as deej.local
func (ws *WebsocketIO) Start() error {

	// don't allow multiple concurrent servers
	if ws.running {
		ws.logger.Warn("Already running, can't start another without closing first")
		return errors.New("websocket: server already active")
	}

	ws.port = ws.deej.config.WebsocketPort
	if ws.port <= 0 {
		ws.port = defaultWebsocketPort
	}

	mux := http.NewServeMux()
	mux.HandleFunc("/", ws.handleConnection)

	ws.server = &http.Server{
		Addr:    fmt.Sprintf(":%d", ws.port),
		Handler: mux,
	}

	go func() {
		err := ws.server.ListenAndServe()
		if err != nil && err != http.ErrServerClosed {
			ws.logger.Warnw("Websocket server failed", "error", err)
		}
	}()

	// advertise deej.local over mDNS (best effort - the ESP retries discovery if this fails)
	var err error
	ws.mdnsResponder, err = startMdnsResponder(ws.logger, ws.port)
	if err != nil {
		ws.logger.Warnw("Failed to start mDNS responder, ESP discovery will retry", "error", err)
	}

	ws.running = true
	ws.startedOnce = true
	ws.logger.Infow("Websocket server listening", "address", fmt.Sprintf(":%d", ws.port), "hostname", "deej.local")

	return nil
}

// Stop signals us to shut down our websocket server, if one is active
func (ws *WebsocketIO) Stop() {
	if !ws.running {
		ws.logger.Debug("Not currently running, nothing to stop")
		return
	}

	ws.logger.Debug("Shutting down websocket server")
	ws.running = false

	// close all client connections
	ws.clientsLock.Lock()
	for conn := range ws.clients {
		conn.Close()
	}
	ws.clients = map[*websocket.Conn]struct{}{}
	ws.clientsLock.Unlock()

	// shut down the http server with a short grace period
	if ws.server != nil {
		ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
		defer cancel()

		if err := ws.server.Shutdown(ctx); err != nil {
			ws.logger.Warnw("Failed to shut down websocket server", "error", err)
		}
	}

	if ws.mdnsResponder != nil {
		ws.mdnsResponder.Shutdown()
		ws.mdnsResponder = nil
	}
	ws.logger.Debug("Websocket server shut down")
}

// SubscribeToSliderMoveEvents returns an unbuffered channel that receives
// a sliderMoveEvent struct every time a slider moves
func (ws *WebsocketIO) SubscribeToSliderMoveEvents() chan SliderMoveEvent {
	ch := make(chan SliderMoveEvent)

	ws.consumersLock.Lock()
	ws.sliderMoveConsumers = append(ws.sliderMoveConsumers, ch)
	ws.consumersLock.Unlock()

	return ch
}

func (ws *WebsocketIO) handleConnection(w http.ResponseWriter, r *http.Request) {
	// only websocket upgrades are welcome here - the ESP's web UI is served by the ESP itself
	if !websocket.IsWebSocketUpgrade(r) {
		http.Error(w, "deej websocket endpoint", http.StatusBadRequest)
		return
	}

	conn, err := websocketUpgrader.Upgrade(w, r, nil)
	if err != nil {
		ws.logger.Warnw("Failed to upgrade websocket connection", "error", err)
		return
	}

	conn.SetReadLimit(1024)
	conn.SetReadDeadline(time.Now().Add(60 * time.Second))

	ws.clientsLock.Lock()
	ws.clients[conn] = struct{}{}
	ws.clientsLock.Unlock()

	// each connection gets its own parser: per-device dedupe state,
	// no shared mutable state, no races between multiple ESPs
	parser := newSliderLineParser(ws.logger, ws.deej.config, ws.deej.Verbose())
	parserChannel := parser.subscribe()

	// forward this connection's slider move events to all our consumers
	go func() {
		for event := range parserChannel {
			ws.forwardSliderMoveEvent(event)
		}
	}()

	// ping the client every 20 seconds; combined with the 60s read deadline,
	// this closes connections to a powered-off ESP within a minute
	go func() {
		ticker := time.NewTicker(20 * time.Second)
		defer ticker.Stop()

		for range ticker.C {
			if err := conn.WriteControl(websocket.PingMessage, nil, time.Now().Add(5*time.Second)); err != nil {
				return
			}
		}
	}()

	for {
		messageType, message, err := conn.ReadMessage()
		if err != nil {
			ws.removeClient(conn)
			conn.Close()
			close(parserChannel)
			return
		}

		if messageType == websocket.TextMessage {
			// receiving a message means the ESP is still alive - reset the deadline
			conn.SetReadDeadline(time.Now().Add(60 * time.Second))
			parser.handleLine(string(message))
		}
	}
}

// forwardSliderMoveEvent delivers a move event to all of our subscribers
func (ws *WebsocketIO) forwardSliderMoveEvent(event SliderMoveEvent) {
	ws.consumersLock.Lock()
	consumers := make([]chan SliderMoveEvent, len(ws.sliderMoveConsumers))
	copy(consumers, ws.sliderMoveConsumers)
	ws.consumersLock.Unlock()

	for _, consumer := range consumers {
		consumer <- event
	}
}

func (ws *WebsocketIO) removeClient(conn *websocket.Conn) {
	ws.clientsLock.Lock()
	delete(ws.clients, conn)
	ws.clientsLock.Unlock()
}

// multicastInterfaces returns the interfaces that are up, multicast-capable,
// and not loopback
func multicastInterfaces() []net.Interface {
	ifaces := []net.Interface{}

	all, err := net.Interfaces()
	if err != nil {
		return ifaces
	}

	for _, iface := range all {
		if iface.Flags&net.FlagUp == 0 || iface.Flags&net.FlagMulticast == 0 || iface.Flags&net.FlagLoopback != 0 {
			continue
		}

		ifaces = append(ifaces, iface)
	}

	return ifaces
}

// localIPv4Addresses returns the machine's non-loopback IPv4 addresses,
// used to publish A records for the deej.local hostname over mDNS
func localIPv4Addresses() []net.IP {
	ips := []net.IP{}

	ifaces, err := net.Interfaces()
	if err != nil {
		return ips
	}

	for _, iface := range ifaces {
		if iface.Flags&net.FlagUp == 0 {
			continue
		}

		addrs, err := iface.Addrs()
		if err != nil {
			continue
		}

		for _, addr := range addrs {
			ip, _, err := net.ParseCIDR(addr.String())
			if err != nil {
				continue
			}

			ipv4 := ip.To4()
			if ipv4 == nil || ipv4.IsLoopback() || ipv4.IsLinkLocalUnicast() {
				continue
			}

			ips = append(ips, ipv4)
		}
	}

	return ips
}

const (
	// mdns group address and port for multicast DNS
	mdnsGroupAddress = "224.0.0.251"
	mdnsPort         = 5353

	// the service and hostname we advertise
	mdnsServiceName  = "_deej._tcp.local."
	mdnsInstanceName = "deej._deej._tcp.local."
	mdnsHostname     = "deej.local."

	// record TTL, in seconds
	mdnsTTL = 120
)

// mdnsResponder answers mDNS queries for the deej service and the deej.local
// hostname on every multicast-capable interface. a custom responder is used
// because common Go mDNS libraries either can't answer hostname A queries
// (grandcat/zeroconf) or can't receive multicast on Windows (hashicorp/mdns)
type mdnsResponder struct {
	logger *zap.SugaredLogger
	port   int

	conn        *ipv4.PacketConn
	ifaces      []interfaceInfo
	stopChannel chan bool
	stopped     chan bool
}

// interfaceInfo pairs a multicast-capable interface with its IP subnets,
// used to route mDNS responses out the interface the query arrived on
type interfaceInfo struct {
	iface  net.Interface
	subnet *net.IPNet
}

// startMdnsResponder binds an mDNS socket, joins the multicast group on all
// multicast-capable interfaces, and starts answering queries in the background
func startMdnsResponder(logger *zap.SugaredLogger, port int) (*mdnsResponder, error) {
	// bind to the 224.0.0.0 wildcard - unlike a direct 224.0.0.251 bind this
	// reliably receives multicast on Windows even alongside other mDNS users
	udpConn, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.ParseIP("224.0.0.0"), Port: mdnsPort})
	if err != nil {
		return nil, fmt.Errorf("bind mDNS socket: %w", err)
	}

	pkConn := ipv4.NewPacketConn(udpConn)
	pkConn.SetControlMessage(ipv4.FlagInterface, true)

	ifaces := []interfaceInfo{}

	for _, iface := range multicastInterfaces() {
		if err := pkConn.JoinGroup(&iface, &net.UDPAddr{IP: net.ParseIP(mdnsGroupAddress)}); err != nil {
			logger.Warnw("Failed to join mDNS group", "error", err, "iface", iface.Name)
			continue
		}

		ifaces = append(ifaces, interfaceInfo{iface: iface, subnet: firstSubnet(&iface)})
	}

	r := &mdnsResponder{
		logger:      logger,
		port:        port,
		conn:        pkConn,
		ifaces:      ifaces,
		stopChannel: make(chan bool, 1),
		stopped:     make(chan bool),
	}

	go r.serve()

	return r, nil
}

// firstSubnet returns the interface's first IPv4 subnet, or nil
func firstSubnet(iface *net.Interface) *net.IPNet {
	addrs, err := iface.Addrs()
	if err != nil {
		return nil
	}

	for _, addr := range addrs {
		if ipnet, ok := addr.(*net.IPNet); ok && ipnet.IP.To4() != nil {
			return ipnet
		}
	}

	return nil
}

// interfaceForSource returns the interface whose subnet contains the given
// source IP, or nil. used to route responses back out the receiving interface
func (r *mdnsResponder) interfaceForSource(ip net.IP) *net.Interface {
	for i := range r.ifaces {
		info := &r.ifaces[i]

		if info.subnet != nil && info.subnet.Contains(ip) {
			return &info.iface
		}
	}

	return nil
}

// Shutdown stops the responder and releases the mDNS socket
func (r *mdnsResponder) Shutdown() {
	r.stopChannel <- true
	<-r.stopped
	r.conn.Close()
}

func (r *mdnsResponder) serve() {
	defer close(r.stopped)

	buf := make([]byte, 65536)

	for {
		select {
		case <-r.stopChannel:
			return
		default:
		}

		// poll for shutdown at least every 250ms
		_ = r.conn.SetReadDeadline(time.Now().Add(250 * time.Millisecond))

		n, _, from, err := r.conn.ReadFrom(buf)
		if err != nil {
			if netErr, ok := err.(net.Error); ok && netErr.Timeout() {
				continue
			}

			// socket error - stop serving
			return
		}

		var msg dns.Msg
		if err := msg.Unpack(buf[:n]); err != nil {
			continue
		}

		// only answer queries, not other responders' announcements
		if msg.Response {
			continue
		}

		resp := r.answer(&msg)
		if resp == nil {
			continue
		}

		out, err := resp.Pack()
		if err != nil {
			continue
		}

		// respond on the multicast group so every querier hears it, routed
		// out the interface the query arrived on (the ESP may be on the LAN)
		var fromIP net.IP
		if udpAddr, ok := from.(*net.UDPAddr); ok {
			fromIP = udpAddr.IP
		}

		if iface := r.interfaceForSource(fromIP); iface != nil {
			_ = r.conn.SetMulticastInterface(iface)
		}

		if _, err := r.conn.WriteTo(out, nil, &net.UDPAddr{IP: net.ParseIP(mdnsGroupAddress), Port: mdnsPort}); err != nil {
			r.logger.Warnw("Failed to send mDNS response", "error", err)
		} else {
			r.logger.Debugw("Answered mDNS query", "question", msg.Question[0].Name, "from", from)
		}
	}
}

// answer builds an mDNS response for the given query, or nil if it has
// nothing to say about it
func (r *mdnsResponder) answer(query *dns.Msg) *dns.Msg {
	resp := new(dns.Msg)
	resp.SetReply(query)
	resp.Authoritative = true

	for _, q := range query.Question {
		switch {
		case q.Qtype == dns.TypePTR && q.Name == mdnsServiceName:
			// service discovery - PTR plus SRV/TXT/A in the additional section
			resp.Answer = append(resp.Answer, &dns.PTR{
				Hdr: dns.RR_Header{Name: mdnsServiceName, Rrtype: dns.TypePTR, Class: dns.ClassINET, Ttl: mdnsTTL},
				Ptr: mdnsInstanceName,
			})

			resp.Extra = append(resp.Extra, r.srvRecord(), r.txtRecord())
			resp.Extra = append(resp.Extra, r.aRecords()...)

		case q.Qtype == dns.TypeSRV && q.Name == mdnsInstanceName:
			resp.Answer = append(resp.Answer, r.srvRecord())
			resp.Extra = append(resp.Extra, r.aRecords()...)

		case q.Qtype == dns.TypeTXT && q.Name == mdnsInstanceName:
			resp.Answer = append(resp.Answer, r.txtRecord())

		case q.Qtype == dns.TypeA && q.Name == mdnsHostname:
			resp.Answer = append(resp.Answer, r.aRecords()...)
		}
	}

	if len(resp.Answer) == 0 {
		return nil
	}

	return resp
}

func (r *mdnsResponder) srvRecord() *dns.SRV {
	return &dns.SRV{
		Hdr:      dns.RR_Header{Name: mdnsInstanceName, Rrtype: dns.TypeSRV, Class: dns.ClassINET, Ttl: mdnsTTL},
		Priority: 0,
		Weight:   0,
		Port:     uint16(r.port),
		Target:   mdnsHostname,
	}
}

func (r *mdnsResponder) txtRecord() *dns.TXT {
	return &dns.TXT{
		Hdr: dns.RR_Header{Name: mdnsInstanceName, Rrtype: dns.TypeTXT, Class: dns.ClassINET, Ttl: mdnsTTL},
		Txt: []string{},
	}
}

func (r *mdnsResponder) aRecords() []dns.RR {
	records := []dns.RR{}

	for _, ip := range localIPv4Addresses() {
		records = append(records, &dns.A{
			Hdr: dns.RR_Header{Name: mdnsHostname, Rrtype: dns.TypeA, Class: dns.ClassINET, Ttl: mdnsTTL},
			A:   ip,
		})
	}

	return records
}

func (ws *WebsocketIO) setupOnConfigReload() {
	configReloadedChannel := ws.deej.config.SubscribeToChanges()

	const stopDelay = 50 * time.Millisecond

	go func() {
		for {
			select {
			case <-configReloadedChannel:

				// if the port has changed, attempt to stop and start the server
				if ws.startedOnce && ws.deej.config.WebsocketPort != ws.port {

					ws.logger.Info("Detected change in websocket port, attempting to renew server")
					ws.Stop()

					// let the server close
					<-time.After(stopDelay)

					if err := ws.Start(); err != nil {
						ws.logger.Warnw("Failed to renew server after port change", "error", err)
					} else {
						ws.logger.Debug("Renewed server successfully")
					}
				}
			}
		}
	}()
}
