package com.example.cn;

import java.io.ByteArrayInputStream;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.security.GeneralSecurityException;
import java.security.cert.Certificate;
import java.security.cert.CertPath;
import java.security.cert.CertPathValidator;
import java.security.cert.CertificateException;
import java.security.cert.CertificateFactory;
import java.security.cert.CertificateParsingException;
import java.security.cert.PKIXParameters;
import java.security.cert.TrustAnchor;
import java.security.cert.X509Certificate;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.HashSet;
import java.util.Set;
import java.util.List;
import javax.net.ssl.SSLContext;
import javax.net.ssl.SSLParameters;
import javax.net.ssl.SSLSession;
import javax.net.ssl.SSLSocket;
import javax.net.ssl.TrustManager;
import javax.net.ssl.TrustManagerFactory;
import javax.net.ssl.X509TrustManager;

/**
 * OS TLS (Conscrypt) backend for the native engine's TlsSocket on Android.
 *
 * Android does not ship OpenSSL 3 (libssl.so.3); its system libssl.so is BoringSSL with a
 * private ABI. Routing HTTPS through javax.net.ssl.SSLSocket gives us the OS-maintained TLS 1.3
 * stack and system trust store without vendoring crypto code.
 *
 * Security invariants (mirror desktop OpenSSL backend):
 *  - Peer certificate chain verification ALWAYS enforced against system CAs (+ optional extra PEM).
 *  - Hostname / IP SAN verification ALWAYS enforced via setEndpointIdentificationAlgorithm("HTTPS").
 *  - Minimum protocol version TLS 1.2; SSLv3 / TLS 1.0 / TLS 1.1 disabled.
 *  - SNI is sent by Conscrypt for DNS hostnames and omitted for IP literals.
 */
public final class ToyTlsSocket {
    private Socket rawSocket;
    private SSLSocket sslSocket;
    private boolean closed;

    public ToyTlsSocket() {}

    public static String providerDescription() {
        try {
            SSLContext ctx = SSLContext.getDefault();
            return "Android " + ctx.getProvider().getName() + " "
                    + ctx.getProvider().getVersion() + " ("
                    + ctx.getProtocol() + ", SSLSocket)";
        } catch (GeneralSecurityException e) {
            return "Android Conscrypt (SSLSocket)";
        }
    }

    /**
     * Connects TCP and completes a verified TLS handshake.
     *
     * @return {protocol, cipherSuite, subjectCN, issuerCN, subjectDN, dnsSansCsv, ipSansCsv}
     */
    public synchronized String[] connect(
            String host, int port, int connectTimeoutMs, int readTimeoutMs, String extraCaFile)
            throws IOException {
        closeQuietly();
        closed = false;
        try {
            SSLContext ctx = buildContext(extraCaFile);
            Socket raw = new Socket();
            raw.connect(new InetSocketAddress(host, port), Math.max(1, connectTimeoutMs));
            raw.setTcpNoDelay(true);
            raw.setSoTimeout(Math.max(1, readTimeoutMs));
            rawSocket = raw;

            SSLSocket ssl = (SSLSocket) ctx.getSocketFactory().createSocket(raw, host, port, true);
            sslSocket = ssl;
            List<String> protos = new ArrayList<>();
            for (String p : ssl.getSupportedProtocols()) {
                if ("TLSv1.2".equals(p) || "TLSv1.3".equals(p)) protos.add(p);
            }
            if (protos.isEmpty()) throw new IOException("device supports neither TLS 1.2 nor TLS 1.3");
            ssl.setEnabledProtocols(protos.toArray(new String[0]));

            SSLParameters params = ssl.getSSLParameters();
            params.setEndpointIdentificationAlgorithm("HTTPS");
            ssl.setSSLParameters(params);
            ssl.setUseClientMode(true);
            ssl.startHandshake();

            if (closed) throw new IOException("connection cancelled");
            return extractSessionInfo(ssl.getSession());
        } catch (GeneralSecurityException e) {
            closeQuietly();
            throw new IOException("TLS context init failed: " + e.getMessage(), e);
        } catch (IOException | RuntimeException e) {
            closeQuietly();
            throw e;
        }
    }

    public synchronized void write(byte[] buf, int off, int len, int timeoutMs) throws IOException {
        if (sslSocket == null || closed) throw new IOException("TLS socket is closed");
        // timeoutMs bounds reads via SO_TIMEOUT; TLS writes flush directly to the TCP send buffer.
        sslSocket.getOutputStream().write(buf, off, len);
        sslSocket.getOutputStream().flush();
    }

    public synchronized int read(byte[] buf, int off, int len, int timeoutMs) throws IOException {
        if (sslSocket == null || closed) throw new IOException("TLS socket is closed");
        sslSocket.setSoTimeout(Math.max(1, timeoutMs));
        return sslSocket.getInputStream().read(buf, off, len);
    }

    public synchronized void close() {
        closeQuietly();
    }

    private void closeQuietly() {
        closed = true;
        if (sslSocket != null) {
            try {
                sslSocket.close();
            } catch (IOException ignored) {
                // Best-effort teardown.
            }
            sslSocket = null;
        }
        if (rawSocket != null) {
            try {
                rawSocket.close();
            } catch (IOException ignored) {
                // Best-effort teardown.
            }
            rawSocket = null;
        }
    }

    private static SSLContext buildContext(String extraCaFile) throws GeneralSecurityException, IOException {
        TrustManagerFactory sysTmf =
                TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm());
        sysTmf.init((java.security.KeyStore) null);
        X509TrustManager systemTm = firstX509(sysTmf.getTrustManagers());
        if (systemTm == null) throw new GeneralSecurityException("no system X509TrustManager");

        X509TrustManager tm = systemTm;
        if (extraCaFile != null && !extraCaFile.isEmpty()) {
            CertificateFactory cf = CertificateFactory.getInstance("X.509");
            Collection<? extends Certificate> certs;
            try (InputStream in = new FileInputStream(extraCaFile)) {
                certs = cf.generateCertificates(in);
            }
            Set<TrustAnchor> anchors = new HashSet<>();
            for (Certificate c : certs) {
                if (c instanceof X509Certificate) anchors.add(new TrustAnchor((X509Certificate) c, null));
            }
            if (!anchors.isEmpty()) tm = new CombinedTrustManager(systemTm, anchors);
        }

        SSLContext ctx = SSLContext.getInstance("TLS");
        ctx.init(null, new TrustManager[] {tm}, null);
        return ctx;
    }

    private static X509TrustManager firstX509(TrustManager[] tms) {
        for (TrustManager tm : tms) {
            if (tm instanceof X509TrustManager) return (X509TrustManager) tm;
        }
        return null;
    }

    private static String[] extractSessionInfo(SSLSession session) throws IOException {
        String protocol = safe(session.getProtocol());
        String cipher = safe(session.getCipherSuite());
        String subjectCn = "";
        String issuerCn = "";
        String subjectDn = "";
        StringBuilder dns = new StringBuilder();
        StringBuilder ips = new StringBuilder();
        try {
            Certificate[] peers = session.getPeerCertificates();
            if (peers.length > 0 && peers[0] instanceof X509Certificate) {
                X509Certificate leaf = (X509Certificate) peers[0];
                subjectDn = leaf.getSubjectX500Principal().getName();
                String issuerDn = leaf.getIssuerX500Principal().getName();
                subjectCn = extractCn(subjectDn);
                issuerCn = extractCn(issuerDn);
                Collection<List<?>> sans = leaf.getSubjectAlternativeNames();
                if (sans != null) {
                    int count = 0;
                    for (List<?> entry : sans) {
                        if (entry == null || entry.size() < 2 || !(entry.get(0) instanceof Integer)) continue;
                        int type = (Integer) entry.get(0);
                        Object val = entry.get(1);
                        if (val == null || count >= 64) continue;
                        if (type == 2) {
                            appendCsv(dns, val.toString());
                            count++;
                        } else if (type == 7) {
                            String ip = val instanceof byte[] ? formatIp((byte[]) val) : val.toString();
                            appendCsv(ips, ip);
                            count++;
                        }
                    }
                }
            }
        } catch (javax.net.ssl.SSLPeerUnverifiedException e) {
            throw new IOException("peer did not present a verified certificate", e);
        } catch (CertificateParsingException e) {
            throw new IOException("malformed peer certificate subjectAltName", e);
        }
        return new String[] {
            protocol, cipher, subjectCn, issuerCn, subjectDn, dns.toString(), ips.toString()
        };
    }

    private static String formatIp(byte[] b) {
        if (b.length == 4) {
            return (b[0] & 0xff) + "." + (b[1] & 0xff) + "." + (b[2] & 0xff) + "." + (b[3] & 0xff);
        }
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i + 1 < b.length; i += 2) {
            if (i > 0) sb.append(':');
            int v = ((b[i] & 0xff) << 8) | (b[i + 1] & 0xff);
            sb.append(Integer.toHexString(v));
        }
        return sb.toString();
    }

    private static void appendCsv(StringBuilder sb, String v) {
        if (v.isEmpty() || v.indexOf(',') >= 0) return;
        if (sb.length() > 0) sb.append(',');
        sb.append(v);
    }

    /**
     * Minimal RFC 2253 DN parser for the last/most-specific CN RDN (Android has no javax.naming).
     * Handles quoted attribute values ("CN=a,b") and backslash escapes (\\, \\\", \\,).
     */
    private static String extractCn(String dn) {
        if (dn == null || dn.isEmpty()) return "";
        String found = null;
        int i = 0;
        final int n = dn.length();
        while (i < n) {
            while (i < n && (dn.charAt(i) == ' ' || dn.charAt(i) == ',' || dn.charAt(i) == ';')) i++;
            int eq = i;
            while (eq < n && dn.charAt(eq) != '=' && dn.charAt(eq) != ',') eq++;
            if (eq >= n || dn.charAt(eq) != '=') break;
            String attr = dn.substring(i, eq).trim();
            int vStart = eq + 1;
            while (vStart < n && dn.charAt(vStart) == ' ') vStart++;
            StringBuilder val = new StringBuilder();
            int j = vStart;
            if (j < n && dn.charAt(j) == '"') {
                j++;
                while (j < n) {
                    char c = dn.charAt(j++);
                    if (c == '\\' && j < n) val.append(dn.charAt(j++));
                    else if (c == '"') break;
                    else val.append(c);
                }
            } else {
                while (j < n) {
                    char c = dn.charAt(j);
                    if (c == '\\' && j + 1 < n) {
                        val.append(dn.charAt(j + 1));
                        j += 2;
                    } else if (c == ',') {
                        break;
                    } else {
                        val.append(c);
                        j++;
                    }
                }
            }
            if ("CN".equalsIgnoreCase(attr)) found = val.toString().trim();
            i = j + 1;
        }
        return found != null && !found.isEmpty() ? found : dn;
    }

    private static String safe(String s) {
        return s == null ? "" : s;
    }

    /** Trusts system CAs OR an explicitly supplied PEM bundle; never accepts untrusted chains. */
    private static final class CombinedTrustManager implements X509TrustManager {
        private final X509TrustManager primary;
        private final Set<TrustAnchor> extraAnchors;

        CombinedTrustManager(X509TrustManager primary, Set<TrustAnchor> extraAnchors) {
            this.primary = primary;
            this.extraAnchors = extraAnchors;
        }

        @Override
        public void checkClientTrusted(X509Certificate[] chain, String authType)
                throws CertificateException {
            primary.checkClientTrusted(chain, authType);
        }

        @Override
        public void checkServerTrusted(X509Certificate[] chain, String authType)
                throws CertificateException {
            try {
                primary.checkServerTrusted(chain, authType);
                return;
            } catch (CertificateException systemFailure) {
                // Fall through to full PKIX validation against the extra trust anchors below.
            }
            try {
                CertificateFactory cf = CertificateFactory.getInstance("X.509");
                CertPath path = cf.generateCertPath(Arrays.asList(chain));
                PKIXParameters params = new PKIXParameters(extraAnchors);
                params.setRevocationEnabled(false);
                CertPathValidator.getInstance("PKIX").validate(path, params);
            } catch (GeneralSecurityException e) {
                CertificateException ce =
                        new CertificateException(
                                "certificate untrusted by system CAs and extra CA bundle: " + e.getMessage(), e);
                throw ce;
            }
        }

        @Override
        public X509Certificate[] getAcceptedIssuers() {
            X509Certificate[] a = primary.getAcceptedIssuers();
            X509Certificate[] out = Arrays.copyOf(a, a.length + extraAnchors.size());
            int i = a.length;
            for (TrustAnchor ta : extraAnchors) out[i++] = ta.getTrustedCert();
            return out;
        }
    }
}
