// sapd serves the on-device AMS client using ipatool's SAP engine.
package main

import (
	"context"
	"io"
	"log"
	"net/http"
	"os"
	"path/filepath"
	"sync"

	"github.com/majd/ipatool/v2/internal/sap"
)

var config = sap.Config{
	SetupURL:       "https://fpinit.itunes.apple.com/v1/signSapSetup/legacy",
	CertificateURL: "https://s.mzstatic.com/sap/setupCert.plist",
	Version:        200,
	HardwareID:     []byte{0x02, 0x48, 0x4b, 0x49, 0x4f, 0x53}, // 0x02 + "HKIOS"
}

var (
	mu     sync.Mutex
	signer sap.ActionSigner
)

// get returns a live signer, (re)building it if needed. The setup handshake talks to Apple, so it can
// fail transiently; callers retry via a fresh signer.
func get() (sap.ActionSigner, error) {
	mu.Lock()
	defer mu.Unlock()
	if signer != nil {
		return signer, nil
	}
	s, err := sap.NewSigner(context.Background(), config)
	if err != nil {
		return nil, err
	}
	signer = s
	return signer, nil
}

func drop() {
	mu.Lock()
	if signer != nil {
		_ = signer.Close()
		signer = nil
	}
	mu.Unlock()
}

func sign(body []byte) ([]byte, error) {
	s, err := get()
	if err != nil {
		return nil, err
	}
	sig, err := s.Sign(body)
	if err != nil {
		// the engine may be wedged after a bad handshake; rebuild once and retry
		drop()
		s, err2 := get()
		if err2 != nil {
			return nil, err
		}
		return s.Sign(body)
	}
	return sig, nil
}

func handleSign(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		http.Error(w, "POST only", http.StatusMethodNotAllowed)
		return
	}
	body, err := io.ReadAll(r.Body)
	if err != nil {
		http.Error(w, err.Error(), http.StatusBadRequest)
		return
	}
	sig, err := sign(body)
	if err != nil {
		log.Printf("sign(%d bytes) failed: %v", len(body), err)
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	log.Printf("sign(%d bytes) -> signature %d bytes", len(body), len(sig))
	w.Header().Set("Content-Type", "application/octet-stream")
	_, _ = w.Write(sig)
}

func main() {
	// Listen first, warm in the background. On the phone sapd is started at boot, before the Wi-Fi is up, so
	// the SAP setup handshake (cert GET + setup POST) would block or fail here; doing it up front then kept
	// sapd from ever reaching ListenAndServe, and nothing answered 127.0.0.1:8099. The warm-up is a best
	// effort now -- if it fails because the network is not up yet, the first real /sign rebuilds the signer
	// once the App Store or Weather asks for a signature, by when the Wi-Fi has joined.
	log.SetOutput(os.Stderr)
	// The SAP asset cache (CoreFP, storeagent) is a sibling directory, <dir of this binary>/sapd-home, so its
	// Library/Caches/ipatool/sap is where assets.Load reads. On the phone the boot job runner (init) forces a
	// fixed HOME=/var/mobile and cannot take a HOME= prefix, so sapd sets its own HOME here, before anything
	// reads os.UserCacheDir(). (Harmless on the host, where sapd is run from the build directory with the real
	// HOME; there the cache is ~/.cache, reached through the host HOME, which this only overrides to a sibling
	// that does not exist, so set it only when that sibling's cache is actually present.)
	if exe, err := os.Executable(); err == nil {
		home := filepath.Join(filepath.Dir(exe), "sapd-home")
		if _, err := os.Stat(filepath.Join(home, "Library", "Caches", "ipatool", "sap")); err == nil {
			os.Setenv("HOME", home)
		}
	}
	go func() {
		if _, err := get(); err != nil {
			log.Printf("warning: initial signer setup failed (will retry on first request): %v", err)
		} else {
			log.Printf("sapd: signer ready")
		}
	}()
	http.HandleFunc("/sign", handleSign)
	const addr = "127.0.0.1:8099"
	log.Printf("sapd: listening on %s", addr)
	log.Fatal(http.ListenAndServe(addr, nil))
}
