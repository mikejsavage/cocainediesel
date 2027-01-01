package main

import (
	"bytes"
	"encoding/binary"
	"errors"
	"encoding/json"
	"flag"
	"log"
	"net/http"
	"net/netip"
	"strconv"
	"time"
	"sync"
)

const expiry = 10 * time.Minute
const maxServers = 4096

type Server struct {
	GameID uint8
	GameVersion uint32
	LastHeartbeat time.Time
	IPv4 netip.AddrPort
	IPv6 netip.AddrPort
}

var servers map[ uint64 ] Server
var mutex sync.Mutex

type JsonServer struct {
	GameID uint8 `json:"game"`
	GameVersion uint32 `json:"version"`
	IPv4 string `json:"ipv4,omitempty"`
	IPv6 string `json:"ipv6,omitempty"`
}

func ipToString( ip netip.AddrPort ) string {
	if !ip.IsValid() {
		return ""
	}
	return ip.String()
}

func serversJson( w http.ResponseWriter, r *http.Request ) {
	mutex.Lock()
	defer mutex.Unlock()

	res := make( []JsonServer, 0 )
	for _, server := range servers {
		res = append( res, JsonServer {
			GameID: server.GameID,
			GameVersion: server.GameVersion,
			IPv4: ipToString( server.IPv4 ),
			IPv6: ipToString( server.IPv6 ),
		} )
	}

	w.Header().Set( "Content-Type", "application/json" )
	json.NewEncoder( w ).Encode( res )
}

func ipToBytes( ip netip.Addr, n int ) []byte {
	if ip.IsValid() {
		return ip.AsSlice()
	}

	var zero [16]byte
	return zero[:n]
}

func serversBinary( w http.ResponseWriter, r *http.Request ) {
	q := r.URL.Query()
	game, err1 := strconv.ParseUint( q.Get( "game" ), 16, 8 )
	version, err2 := strconv.ParseUint( q.Get( "version" ), 16, 32 )
	if err1 != nil || err2 != nil {
		http.Error( w, http.StatusText( http.StatusBadRequest ), http.StatusBadRequest )
		return
	}

	mutex.Lock()
	defer mutex.Unlock()

	var b bytes.Buffer
	for _, server := range servers {
		if server.GameID == uint8( game ) && server.GameVersion == uint32( version ) {
			b.Write( ipToBytes( server.IPv4.Addr(), 4 ) )
			binary.Write( &b, binary.LittleEndian, server.IPv4.Port() )
			b.Write( ipToBytes( server.IPv6.Addr(), 16 ) )
			binary.Write( &b, binary.LittleEndian, server.IPv6.Port() )
		}
	}

	w.Header().Set( "Content-Type", "application/octet-stream" )
	w.Write( b.Bytes() )
}

func heartbeat( w http.ResponseWriter, r *http.Request ) {
	q := r.URL.Query()
	game, err1 := strconv.ParseUint( q.Get( "game" ), 16, 8 )
	version, err2 := strconv.ParseUint( q.Get( "version" ), 16, 32 )
	id, err3 := strconv.ParseUint( q.Get( "id" ), 16, 64 )
	port, err4 := strconv.ParseUint( q.Get( "port" ), 10, 16 )
	if err1 != nil || err2 != nil || err3 != nil || err4 != nil || port == 0 {
		http.Error( w, http.StatusText( http.StatusBadRequest ), http.StatusBadRequest )
		return
	}

	if len( servers ) >= maxServers {
		http.Error( w, "Server list is full", http.StatusServiceUnavailable )
		return
	}

	request_ip, err := netip.ParseAddrPort( r.RemoteAddr )
	if err != nil {
		log.Fatal( err )
	}

	mutex.Lock()
	defer mutex.Unlock()

	server := servers[ id ]
	server.GameID = uint8( game )
	server.GameVersion = uint32( version )
	server.LastHeartbeat = time.Now()

	server_ip := netip.AddrPortFrom( request_ip.Addr().Unmap(), uint16( port ) )
	if server_ip.Addr().Is4() {
		server.IPv4 = server_ip
	} else {
		server.IPv6 = server_ip
	}

	servers[ id ] = server
}

func main() {
	listen := flag.String( "listen", ":27950", "listen address" )
	flag.Parse()

	servers = make( map[ uint64 ] Server )

	go func() {
		for now := range time.Tick( time.Minute ) {
			for id, server := range servers {
				if now.Sub( server.LastHeartbeat ) > expiry {
					delete( servers, id )
				}
			}
		}
	}()

	mux := http.NewServeMux()
	mux.HandleFunc( "GET /", serversJson )
	mux.HandleFunc( "GET /bin", serversBinary )
	mux.HandleFunc( "GET /heartbeat", heartbeat )

	http_server := &http.Server {
		Addr: *listen,
		Handler: mux,
		ReadTimeout: 5 * time.Second,
		WriteTimeout: 15 * time.Second,
	}

	err := http_server.ListenAndServe()
	if err != nil && !errors.Is( err, http.ErrServerClosed ) {
		log.Fatal( err )
	}
}
