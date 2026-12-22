package main

import (
	"crypto/cipher"
	"crypto/hmac"
	"crypto/subtle"
	"encoding/binary"
	"fmt"
	"hash"
	"math/bits"
	"os"
	"strconv"

	"golang.org/x/crypto/blake2s"
	"golang.org/x/crypto/chacha20poly1305"
	"golang.org/x/crypto/curve25519"
)

const (
	ringBlocks   = 32
	ringMask     = ringBlocks - 1
	windowSize   = (ringBlocks - 1) * 64
	rejectAfter  = ^uint64(0) - (1 << 13)
	tai64Base    = uint64(0x400000000000000a)
	construction = "Noise_IKpsk2_25519_ChaChaPoly_BLAKE2s"
	identifier   = "WireGuard v1 zx2c4 Jason@zx2c4.com"
	labelMac1    = "mac1----"
)

type replayFilter struct {
	last uint64
	ring [ringBlocks]uint64
}

func (f *replayFilter) check(counter uint64) bool {
	if counter >= rejectAfter {
		return false
	}
	if counter > f.last {
		return true
	}
	if f.last-counter > windowSize {
		return false
	}
	idx := (counter >> 6) & ringMask
	bit := uint64(1) << (counter & 63)
	return (f.ring[idx] & bit) == 0
}

func (f *replayFilter) update(counter uint64) {
	if counter > f.last {
		cur := counter >> 6
		top := f.last >> 6
		diff := cur - top
		if diff > ringBlocks {
			diff = ringBlocks
		}
		for i := uint64(1); i <= diff; i++ {
			f.ring[(top+i)&ringMask] = 0
		}
		f.last = counter
	}
	idx := (counter >> 6) & ringMask
	f.ring[idx] |= uint64(1) << (counter & 63)
}

func newB2s256() hash.Hash {
	h, err := blake2s.New256(nil)
	if err != nil {
		panic(err)
	}
	return h
}

func b2sHash(parts ...[]byte) [32]byte {
	h := newB2s256()
	for _, p := range parts {
		h.Write(p)
	}
	var out [32]byte
	h.Sum(out[:0])
	return out
}

func b2sMac(key []byte, data []byte) [16]byte {
	h, err := blake2s.New128(key)
	if err != nil {
		panic(err)
	}
	h.Write(data)
	var out [16]byte
	h.Sum(out[:0])
	return out
}

func hmacB2s(key []byte, parts ...[]byte) [32]byte {
	m := hmac.New(newB2s256, key)
	for _, p := range parts {
		m.Write(p)
	}
	var out [32]byte
	m.Sum(out[:0])
	return out
}

func kdf1(key [32]byte, inp []byte) [32]byte {
	t0 := hmacB2s(key[:], inp)
	return hmacB2s(t0[:], []byte{1})
}

func kdf2(key [32]byte, inp []byte) ([32]byte, [32]byte) {
	t0 := hmacB2s(key[:], inp)
	t1 := hmacB2s(t0[:], []byte{1})
	t2 := hmacB2s(t0[:], t1[:], []byte{2})
	return t1, t2
}

func kdf3(key [32]byte, inp []byte) ([32]byte, [32]byte, [32]byte) {
	t0 := hmacB2s(key[:], inp)
	t1 := hmacB2s(t0[:], []byte{1})
	t2 := hmacB2s(t0[:], t1[:], []byte{2})
	t3 := hmacB2s(t0[:], t2[:], []byte{3})
	return t1, t2, t3
}

func aeadNew(k [32]byte) cipher.AEAD {
	a, err := chacha20poly1305.New(k[:])
	if err != nil {
		panic(err)
	}
	return a
}

func x25519(priv, pub []byte) []byte {
	out, err := curve25519.X25519(priv, pub)
	if err != nil {
		panic(err)
	}
	return out
}

func handshake() ([32]byte, [32]byte, uint32, uint32) {
	si := [32]byte{
		0x40, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f,
		0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x4b, 0x4c, 0x4d, 0x4e, 0x4f,
	}
	sr := [32]byte{
		0x60, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x6b, 0x6c, 0x6d, 0x6e, 0x6f,
		0x70, 0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x7b, 0x7c, 0x7d, 0x7e, 0x7f,
	}
	ei := [32]byte{
		0x80, 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x8b, 0x8c, 0x8d, 0x8e, 0x8f,
		0x90, 0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0x9b, 0x9c, 0x9d, 0x9e, 0x5f,
	}
	er := [32]byte{
		0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf,
		0xb0, 0xb1, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xbb, 0xbc, 0xbd, 0xbe, 0x5f,
	}
	psk := [32]byte{
		0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
		0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
	}
	siPub := x25519(si[:], curve25519.Basepoint)
	srPub := x25519(sr[:], curve25519.Basepoint)
	eiPub := x25519(ei[:], curve25519.Basepoint)
	erPub := x25519(er[:], curve25519.Basepoint)
	var senderI uint32 = 0x11223344
	var senderR uint32 = 0x55667788
	var zeroNonce [12]byte

	var ts [12]byte
	binary.BigEndian.PutUint64(ts[0:8], tai64Base+1700000000)
	binary.BigEndian.PutUint32(ts[8:12], 123456789)

	initCk := b2sHash([]byte(construction))
	initH := b2sHash(initCk[:], []byte(identifier))
	rmac1Key := b2sHash([]byte(labelMac1), srPub)
	imac1Key := b2sHash([]byte(labelMac1), siPub)

	// Initiator creates Type 1
	cki := initCk
	hi := b2sHash(initH[:], srPub)
	cki = kdf1(cki, eiPub)
	hi = b2sHash(hi[:], eiPub)
	var k [32]byte
	cki, k = kdf2(cki, x25519(ei[:], srPub))
	encStatic := aeadNew(k).Seal(nil, zeroNonce[:], siPub, hi[:])
	hi = b2sHash(hi[:], encStatic)
	cki, k = kdf2(cki, x25519(si[:], srPub))
	encTs := aeadNew(k).Seal(nil, zeroNonce[:], ts[:], hi[:])
	hi = b2sHash(hi[:], encTs)

	var msg1 [148]byte
	msg1[0] = 1
	binary.LittleEndian.PutUint32(msg1[4:8], senderI)
	copy(msg1[8:40], eiPub)
	copy(msg1[40:88], encStatic)
	copy(msg1[88:116], encTs)
	m1 := b2sMac(rmac1Key[:], msg1[0:116])
	copy(msg1[116:132], m1[:])

	// Responder consumes Type 1
	m1chk := b2sMac(rmac1Key[:], msg1[0:116])
	if subtle.ConstantTimeCompare(m1chk[:], msg1[116:132]) != 1 {
		panic("bad mac1")
	}
	ckr := initCk
	hr := b2sHash(initH[:], srPub)
	ckr = kdf1(ckr, msg1[8:40])
	hr = b2sHash(hr[:], msg1[8:40])
	ckr, k = kdf2(ckr, x25519(sr[:], msg1[8:40]))
	decStatic, err := aeadNew(k).Open(nil, zeroNonce[:], msg1[40:88], hr[:])
	if err != nil || subtle.ConstantTimeCompare(decStatic, siPub) != 1 {
		panic("bad static")
	}
	hr = b2sHash(hr[:], msg1[40:88])
	ckr, k = kdf2(ckr, x25519(sr[:], siPub))
	if _, err := aeadNew(k).Open(nil, zeroNonce[:], msg1[88:116], hr[:]); err != nil {
		panic("bad ts")
	}
	hr = b2sHash(hr[:], msg1[88:116])

	// Responder creates Type 2
	ckr = kdf1(ckr, erPub)
	hr = b2sHash(hr[:], erPub)
	ckr = kdf1(ckr, x25519(er[:], msg1[8:40]))
	ckr = kdf1(ckr, x25519(er[:], siPub))
	var tau [32]byte
	ckr, tau, k = kdf3(ckr, psk[:])
	hr = b2sHash(hr[:], tau[:])
	encNothing := aeadNew(k).Seal(nil, zeroNonce[:], nil, hr[:])

	var msg2 [92]byte
	msg2[0] = 2
	binary.LittleEndian.PutUint32(msg2[4:8], senderR)
	binary.LittleEndian.PutUint32(msg2[8:12], senderI)
	copy(msg2[12:44], erPub)
	copy(msg2[44:60], encNothing)
	m2 := b2sMac(imac1Key[:], msg2[0:60])
	copy(msg2[60:76], m2[:])
	rRecv, _ := kdf2(ckr, nil)

	// Initiator consumes Type 2
	m2chk := b2sMac(imac1Key[:], msg2[0:60])
	if subtle.ConstantTimeCompare(m2chk[:], msg2[60:76]) != 1 {
		panic("bad mac2")
	}
	cki = kdf1(cki, msg2[12:44])
	hi = b2sHash(hi[:], msg2[12:44])
	cki = kdf1(cki, x25519(ei[:], msg2[12:44]))
	cki = kdf1(cki, x25519(si[:], msg2[12:44]))
	cki, tau, k = kdf3(cki, psk[:])
	hi = b2sHash(hi[:], tau[:])
	if _, err := aeadNew(k).Open(nil, zeroNonce[:], msg2[44:60], hi[:]); err != nil {
		panic("bad nothing")
	}
	iSend, _ := kdf2(cki, nil)
	return iSend, rRecv, senderI, senderR
}

func main() {
	numPackets := uint64(100000)
	pktSize := uint64(1420)
	if len(os.Args) >= 3 && os.Args[1] == "bench" {
		if v, err := strconv.ParseUint(os.Args[2], 10, 64); err == nil {
			numPackets = v
		}
		if len(os.Args) >= 4 {
			if v, err := strconv.ParseUint(os.Args[3], 10, 64); err == nil {
				pktSize = v
			}
		}
	}
	iSend, rRecv, _, senderR := handshake()
	sendAead := aeadNew(iSend)
	recvAead := aeadNew(rRecv)
	var rf replayFilter

	plain := make([]byte, pktSize)
	for j := uint64(0); j < pktSize; j++ {
		plain[j] = byte((j*31 + 7) & 0xff)
	}
	wire := make([]byte, pktSize+32)
	out := make([]byte, pktSize)
	var nonce [12]byte
	var acc uint64

	for i := uint64(0); i < numPackets; i++ {
		if pktSize >= 4 {
			binary.LittleEndian.PutUint32(plain[0:4], uint32(i))
		}
		wire[0] = 4
		wire[1] = 0
		wire[2] = 0
		wire[3] = 0
		binary.LittleEndian.PutUint32(wire[4:8], senderR)
		binary.LittleEndian.PutUint64(wire[8:16], i)
		binary.LittleEndian.PutUint64(nonce[4:12], i)
		wire = sendAead.Seal(wire[:16], nonce[:], plain, nil)

		if len(wire) < 32 || wire[0] != 4 || wire[1] != 0 || wire[2] != 0 || wire[3] != 0 {
			panic("bad hdr")
		}
		if binary.LittleEndian.Uint32(wire[4:8]) != senderR {
			panic("bad idx")
		}
		ctr := binary.LittleEndian.Uint64(wire[8:16])
		if !rf.check(ctr) {
			panic("replay")
		}
		var err error
		out, err = recvAead.Open(out[:0], nonce[:], wire[16:], nil)
		if err != nil || uint64(len(out)) != pktSize {
			panic("bad open")
		}
		rf.update(ctr)

		pw := uint64(len(out))
		if pktSize >= 8 {
			pw = binary.LittleEndian.Uint64(out[0:8])
		}
		tw := binary.LittleEndian.Uint64(wire[16+pktSize : 24+pktSize])
		x := acc ^ pw ^ bits.RotateLeft64(tw, 17)
		acc = x*0x9e3779b97f4a7c15 + 0x517cc1b727220a95
	}

	keyPrefix := binary.BigEndian.Uint64(iSend[0:8])
	fmt.Printf("ok packets=%d size=%d key=%016x digest=%016x\n", numPackets, pktSize, keyPrefix, acc)
}