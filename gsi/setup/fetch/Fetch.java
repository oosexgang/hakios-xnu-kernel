/*
 * darwin-setup's way to Apple's servers: HTTPS, which the phone's own Java has (Conscrypt and the system's list of
 * authorities) and nothing else on it that a program without Android's framework can use. Run by app_process on the phone
 * and by any java elsewhere. Requests are lines on the input:
 *
 *   size URL                       the length of what is there, as text
 *   get URL FIRST LAST             those bytes of it
 *   key URL ENCAPSULATED WRAPPED   the key of an encrypted image: Apple's private key at URL opens WRAPPED (base64; RFC 9180,
 *                                  DHKEM P-256 with HKDF-SHA256, AES-256-GCM, base mode)
 *
 * Each is answered with "ok LENGTH" and the bytes, or with "no WHY". No server but Apple's is asked for anything.
 *
 * Without Android's netd nothing answers bionic's resolver: with the property dns=ADDRESS[,ADDRESS] names are asked for here.
 */
package darwin;

import java.io.*;
import java.math.BigInteger;
import java.net.*;
import java.nio.charset.StandardCharsets;
import java.security.*;
import java.security.interfaces.*;
import java.security.spec.*;
import java.util.*;
import javax.crypto.*;
import javax.crypto.spec.*;
import javax.net.ssl.*;

public final class Fetch {
	private static final int WAIT = 30000;

	public static void main(String[] args) throws Exception {
		BufferedReader in = new BufferedReader(new InputStreamReader(System.in, StandardCharsets.US_ASCII));
		OutputStream out = new BufferedOutputStream(new FileOutputStream(FileDescriptor.out), 1 << 16);
		for (String line; (line = in.readLine()) != null; out.flush()) {
			String[] a = line.trim().split(" ");
			boolean begun = false;
			try {
				if (a[0].equals("size") && a.length == 2) {
					Answer r = ask("HEAD", a[1], null);
					r.close();
					if (r.status != 200 || r.length < 0) {
						throw new IOException("the server answered " + r.status);
					}
					bytes(out, Long.toString(r.length).getBytes(StandardCharsets.US_ASCII));
				} else if (a[0].equals("get") && a.length == 4) {
					long n = Long.parseLong(a[3]) - Long.parseLong(a[2]) + 1;
					Answer r = ask("GET", a[1], "bytes=" + a[2] + "-" + a[3]);
					if (r.status != 206 || r.length != n) {
						r.close();
						throw new IOException("the server answered " + r.status + " with " + r.length + " bytes");
					}
					out.write(("ok " + n + "\n").getBytes(StandardCharsets.US_ASCII));
					begun = true;
					byte[] b = new byte[1 << 18];
					while (n > 0) {
						int got = r.body.read(b, 0, (int) Math.min(b.length, n));
						if (got < 0) {
							throw new EOFException();
						}
						out.write(b, 0, got);
						n -= got;
					}
					r.close();
				} else if (a[0].equals("key") && a.length == 4) {
					bytes(out, key(a[1], unbase64(a[2]), unbase64(a[3])));
				} else {
					throw new IOException("no such request");
				}
			} catch (Exception e) {
				if (begun) {
					/* (the length is said already: the other side sees that there is less) */
					out.flush();
					System.exit(1);
				}
				String why = (e.getMessage() == null ? e.toString() : e.getMessage()).replace('\n', ' ');
				out.write(("no " + why.substring(0, Math.min(400, why.length())) + "\n").getBytes(StandardCharsets.US_ASCII));
			}
		}
	}

	private static void bytes(OutputStream out, byte[] b) throws IOException {
		out.write(("ok " + b.length + "\n").getBytes(StandardCharsets.US_ASCII));
		out.write(b);
	}

	/* ---- HTTP, over TLS and nothing else ---- */

	private static final class Answer {
		int status;
		long length = -1;
		InputStream body;
		Socket socket;
		void close() {
			try {
				socket.close();
			} catch (IOException e) {
				/* it is gone */
			}
		}
	}

	private static Answer ask(String method, String address, String range) throws Exception {
		for (int turn = 0; turn < 5; turn++) {
			URI u = new URI(address);
			String host = u.getHost();
			/* (redirects too: a server asked over TLS does not get to send this elsewhere without it) */
			if (!"https".equals(u.getScheme()) || host == null || !(host.endsWith(".apple.com") || host.endsWith(".cdn-apple.com"))) {
				throw new IOException("not an address of Apple's: " + address);
			}
			Answer r = new Answer();
			Socket plain = new Socket();
			plain.setSoTimeout(WAIT);
			plain.connect(new InetSocketAddress(resolve(host), 443), WAIT);
			SSLSocket s = (SSLSocket) ((SSLSocketFactory) SSLSocketFactory.getDefault()).createSocket(plain, host, 443, true);
			r.socket = s;
			SSLParameters p = s.getSSLParameters();
			p.setEndpointIdentificationAlgorithm("HTTPS");
			s.setSSLParameters(p);
			s.startHandshake();
			String path = u.getRawPath().isEmpty() ? "/" : u.getRawPath();
			String q = method + " " + path + (u.getRawQuery() == null ? "" : "?" + u.getRawQuery()) + " HTTP/1.1\r\nHost: " + host +
			    "\r\nUser-Agent: darwin-setup\r\nConnection: close\r\nAccept-Encoding: identity\r\n" + (range == null ? "" : "Range: " + range + "\r\n") + "\r\n";
			s.getOutputStream().write(q.getBytes(StandardCharsets.US_ASCII));
			s.getOutputStream().flush();
			r.body = new BufferedInputStream(s.getInputStream(), 1 << 18);
			String line = head(r.body), next = null;
			String[] words = line.split(" ");
			if (words.length < 2 || !words[0].startsWith("HTTP/1.")) {
				throw new IOException("not HTTP: " + line);
			}
			r.status = Integer.parseInt(words[1]);
			while (!(line = head(r.body)).isEmpty()) {
				int colon = line.indexOf(':');
				String name = colon < 0 ? "" : line.substring(0, colon).toLowerCase(Locale.ROOT), value = line.substring(colon + 1).trim();
				if (name.equals("content-length")) {
					r.length = Long.parseLong(value);
				} else if (name.equals("location")) {
					next = value;
				}
			}
			if (r.status / 100 != 3 || next == null) {
				return r;
			}
			r.close();
			address = u.resolve(next).toString();
		}
		throw new IOException("sent from one address to the next");
	}

	private static String head(InputStream in) throws IOException {
		StringBuilder b = new StringBuilder();
		for (int c; (c = in.read()) != '\n';) {
			if (c < 0 || b.length() > 16384) {
				throw new EOFException("the server closed");
			}
			if (c != '\r') {
				b.append((char) c);
			}
		}
		return b.toString();
	}

	/* ---- names ---- */

	private static InetAddress resolve(String host) throws IOException {
		String servers = System.getProperty("dns", "");
		if (servers.isEmpty()) {
			return InetAddress.getByName(host);
		}
		IOException why = null;
		for (int turn = 0; turn < 3; turn++) {
			for (String server : servers.split(",")) {
				try {
					return query(InetAddress.getByName(server), host);
				} catch (IOException e) {
					why = e;
				}
			}
		}
		throw new IOException("no address of " + host + ": " + why.getMessage());
	}

	/* An A record of HOST's from SERVER (RFC 1035), which follows the aliases itself */
	private static InetAddress query(InetAddress server, String host) throws IOException {
		int id = new SecureRandom().nextInt(65536);
		ByteArrayOutputStream b = new ByteArrayOutputStream();
		DataOutputStream d = new DataOutputStream(b);
		for (int v : new int[] {id, 0x0100, 1, 0, 0, 0}) {
			d.writeShort(v);
		}
		for (String label : host.split("\\.")) {
			d.writeByte(label.length());
			d.writeBytes(label);
		}
		d.writeByte(0);
		d.writeShort(1);
		d.writeShort(1);
		try (DatagramSocket s = new DatagramSocket()) {
			s.setSoTimeout(3000);
			s.connect(server, 53);
			s.send(new DatagramPacket(b.toByteArray(), b.size()));
			byte[] m = new byte[1500];
			DatagramPacket p = new DatagramPacket(m, m.length);
			s.receive(p);
			int n = p.getLength();
			if (n < 12 || two(m, 0) != id || (m[2] & 0x80) == 0) {
				throw new IOException("an answer to another question");
			}
			int at = 12;
			for (int i = two(m, 4); i > 0; i--) {
				at = past(m, at, n) + 4;
			}
			for (int i = two(m, 6); i > 0; i--) {
				at = past(m, at, n);
				if (at + 10 > n) {
					break;
				}
				int type = two(m, at), length = two(m, at + 8);
				at += 10;
				if (type == 1 && length == 4 && at + 4 <= n) {
					return InetAddress.getByAddress(host, Arrays.copyOfRange(m, at, at + 4));
				}
				at += length;
			}
			throw new IOException("the name server knows none (" + (m[3] & 15) + ")");
		}
	}

	private static int two(byte[] m, int at) {
		return (m[at] & 255) << 8 | m[at + 1] & 255;
	}

	private static int past(byte[] m, int at, int n) throws IOException {
		while (at < n) {
			int c = m[at] & 255;
			if (c == 0) {
				return at + 1;
			}
			if (c >= 0xc0) {
				return at + 2;
			}
			at += 1 + c;
		}
		throw new IOException("an answer cut short");
	}

	/* ---- the key of an image ---- */

	private static byte[] key(String url, byte[] enc, byte[] wrapped) throws Exception {
		Answer r = ask("GET", url, null);
		ByteArrayOutputStream pem = new ByteArrayOutputStream();
		byte[] b = new byte[4096];
		for (int n; pem.size() < 65536 && (n = r.body.read(b)) > 0;) {
			pem.write(b, 0, n);
		}
		r.close();
		if (r.status != 200) {
			throw new IOException("Apple's key server answered " + r.status);
		}
		return open(pem.toString("US-ASCII"), enc, wrapped);
	}

	static byte[] open(String pem, byte[] enc, byte[] wrapped) throws Exception {
		String body = pem.replaceAll("-----[A-Z ]+-----|\\s", "");
		KeyFactory f = KeyFactory.getInstance("EC");
		ECPrivateKey mine = (ECPrivateKey) f.generatePrivate(new PKCS8EncodedKeySpec(unbase64(body)));
		ECParameterSpec curve = mine.getParams();
		PublicKey theirs = f.generatePublic(new ECPublicKeySpec(new ECPoint(new BigInteger(1, Arrays.copyOfRange(enc, 1, 33)),
		    new BigInteger(1, Arrays.copyOfRange(enc, 33, 65))), curve));
		KeyAgreement ka = KeyAgreement.getInstance("ECDH");
		ka.init(mine);
		ka.doPhase(theirs, true);
		byte[] dh = ka.generateSecret(), kem = cat(ascii("KEM"), new byte[] {0, 0x10});
		byte[] suite = cat(ascii("HPKE"), new byte[] {0, 0x10, 0, 1, 0, 2}), none = new byte[0];
		byte[] shared = expand(kem, extract(kem, none, "eae_prk", dh), "shared_secret", cat(enc, point(mine)), 32);
		byte[] context = cat(new byte[1], extract(suite, none, "psk_id_hash", none), extract(suite, none, "info_hash", none));
		byte[] secret = extract(suite, shared, "secret", none);
		Cipher c = Cipher.getInstance("AES/GCM/NoPadding");
		c.init(Cipher.DECRYPT_MODE, new SecretKeySpec(expand(suite, secret, "key", context, 32), "AES"),
		    new GCMParameterSpec(128, expand(suite, secret, "base_nonce", context, 12)));
		return c.doFinal(wrapped);
	}

	/* The public half of KEY, uncompressed: as PKCS#8 carries it (RFC 5915), at the end; else reckoned */
	private static byte[] point(ECPrivateKey key) throws Exception {
		ECParameterSpec c = key.getParams();
		BigInteger p = ((ECFieldFp) c.getCurve().getField()).getP(), a = c.getCurve().getA();
		BigInteger[] at = {c.getGenerator().getAffineX(), c.getGenerator().getAffineY()}, sum = null;
		for (BigInteger k = key.getS(); k.signum() > 0; k = k.shiftRight(1)) {
			if (k.testBit(0)) {
				sum = sum == null ? at : add(sum, at, a, p);
			}
			at = add(at, at, a, p);
		}
		return cat(new byte[] {4}, fixed(sum[0]), fixed(sum[1]));
	}

	private static BigInteger[] add(BigInteger[] m, BigInteger[] n, BigInteger a, BigInteger p) {
		BigInteger l = m[0].equals(n[0])
		    ? m[0].pow(2).multiply(BigInteger.valueOf(3)).add(a).multiply(m[1].shiftLeft(1).modInverse(p)).mod(p)
		    : n[1].subtract(m[1]).multiply(n[0].subtract(m[0]).modInverse(p)).mod(p);
		BigInteger x = l.pow(2).subtract(m[0]).subtract(n[0]).mod(p);
		return new BigInteger[] {x, l.multiply(m[0].subtract(x)).subtract(m[1]).mod(p)};
	}

	private static byte[] fixed(BigInteger v) {
		byte[] b = v.toByteArray(), out = new byte[32];
		int n = Math.min(32, b.length);
		System.arraycopy(b, b.length - n, out, 32 - n, n);
		return out;
	}

	private static byte[] hmac(byte[] key, byte[] data) throws Exception {
		Mac m = Mac.getInstance("HmacSHA256");
		m.init(new SecretKeySpec(key.length == 0 ? new byte[32] : key, "HmacSHA256"));
		return m.doFinal(data);
	}

	private static byte[] extract(byte[] suite, byte[] salt, String label, byte[] ikm) throws Exception {
		return hmac(salt, cat(ascii("HPKE-v1"), suite, ascii(label), ikm));
	}

	/* (32 bytes at the most, which is one block) */
	private static byte[] expand(byte[] suite, byte[] prk, String label, byte[] info, int n) throws Exception {
		return Arrays.copyOf(hmac(prk, cat(new byte[] {0, (byte) n}, ascii("HPKE-v1"), suite, ascii(label), info, new byte[] {1})), n);
	}

	private static byte[] ascii(String s) {
		return s.getBytes(StandardCharsets.US_ASCII);
	}

	private static byte[] unbase64(String s) {
		return Base64.getDecoder().decode(s);
	}

	private static byte[] cat(byte[]... parts) {
		ByteArrayOutputStream b = new ByteArrayOutputStream();
		for (byte[] p : parts) {
			b.write(p, 0, p.length);
		}
		return b.toByteArray();
	}
}
