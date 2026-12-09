# frozen_string_literal: true

require "spec_helper"
require "timeout"

# TLS specs. Run only against a server that exposes the native TLS port:
#   CLICKHOUSE_TLS_HOST=ch.example CLICKHOUSE_TLS_PORT=9440 \
#     CLICKHOUSE_TLS_CA=/path/ca.crt rspec spec/tls_spec.rb
# CLICKHOUSE_TLS_CA is optional (the system CA store is always consulted).
# Needs a gem built with CLICKHOUSE_NATIVE_WITH_OPENSSL=1.
RSpec.describe "TLS (secure: / ssl:)" do
  describe "ssl: false" do
    it "is the same as not passing ssl: (no TLS, no error on any build)" do
      pool = ClickhouseNative::Pool.new(host: "localhost", port: 9000, ssl: false)
      expect(pool.secure).to be(false)
    end
  end

  describe "build without OpenSSL", unless: ClickhouseNative::OPENSSL do
    it "raises TLSUnavailableError for secure: true" do
      expect { ClickhouseNative::Client.new(host: "localhost", port: 9440, secure: true) }
        .to raise_error(ClickhouseNative::TLSUnavailableError, /built without OpenSSL/)
    end

    it "raises TLSUnavailableError for ssl:" do
      expect { ClickhouseNative::Client.new(host: "localhost", ssl: { verify: false }) }
        .to raise_error(ClickhouseNative::TLSUnavailableError)
    end
  end

  describe "build with OpenSSL", if: ClickhouseNative::OPENSSL do
    let(:tls_host) { ENV.fetch("CLICKHOUSE_TLS_HOST", nil) }
    let(:tls_port) { Integer(ENV.fetch("CLICKHOUSE_TLS_PORT", "9440")) }
    let(:ca) { ENV.fetch("CLICKHOUSE_TLS_CA", nil) }
    let(:ssl) { ca ? { ca_file: ca } : {} }

    before { skip "set CLICKHOUSE_TLS_HOST to run TLS specs" unless tls_host }

    it "exposes the linked OpenSSL version" do
      expect(ClickhouseNative::OPENSSL_VERSION).to match(/OpenSSL|LibreSSL/)
    end

    it "queries over TLS" do
      client = ClickhouseNative::Client.new(host: tls_host, port: tls_port, secure: true, ssl:)
      expect(client.secure).to be(true)
      expect(client.query_value("SELECT 1")).to eq(1)
    end

    it "implies secure and port 9440 when only ssl: is given" do
      client = ClickhouseNative::Client.new(host: tls_host, ssl:)
      expect(client.port).to eq(9440)
      expect(client.query_value("SELECT 1")).to eq(1)
    end

    it "rejects a server certificate signed by an unknown CA" do
      other = ENV.fetch("CLICKHOUSE_TLS_OTHER_CA", nil)
      skip "set CLICKHOUSE_TLS_OTHER_CA (a CA that did not sign the server cert)" unless other
      expect { ClickhouseNative::Client.new(host: tls_host, port: tls_port, secure: true, ssl: { ca_file: other }) }
        .to raise_error(ClickhouseNative::TLSError, /verify/)
    end

    it "keeps verification on when verify: is nil" do
      other = ENV.fetch("CLICKHOUSE_TLS_OTHER_CA", nil)
      skip "set CLICKHOUSE_TLS_OTHER_CA (a CA that did not sign the server cert)" unless other
      ssl = { ca_file: other, verify: nil, sni: nil, use_default_ca: nil }
      expect { ClickhouseNative::Client.new(host: tls_host, port: tls_port, secure: true, ssl:) }
        .to raise_error(ClickhouseNative::TLSError, /verify/)
    end

    it "rejects a host name that is not in the certificate" do
      alt = ENV.fetch("CLICKHOUSE_TLS_ALT_HOST", nil)
      skip "set CLICKHOUSE_TLS_ALT_HOST (reaches the server, not in its cert)" unless alt
      expect { ClickhouseNative::Client.new(host: alt, port: tls_port, secure: true, ssl:) }
        .to raise_error(ClickhouseNative::TLSError, /verify/)
    end

    it "accepts String keys in ssl: (as read from a config file)" do
      skip "needs CLICKHOUSE_TLS_CA" unless ca
      client = ClickhouseNative::Client.new(host: tls_host, port: tls_port, secure: true,
                                            ssl: { "ca_file" => ca, "verify" => true })
      expect(client.query_value("SELECT 1")).to eq(1)
    end

    it "rejects unknown ssl keys and ssl: together with secure: false" do
      expect { ClickhouseNative::Client.new(host: tls_host, secure: true, ssl: { cafile: "x" }) }
        .to raise_error(ArgumentError, /unknown ssl option/)
      expect { ClickhouseNative::Client.new(host: tls_host, secure: false, ssl: { verify: false }) }
        .to raise_error(ArgumentError, /secure: false/)
    end

    it "fails fast when a TLS client talks to the plaintext port" do
      plain_port = Integer(ENV.fetch("CLICKHOUSE_PORT", "9000"))
      expect { ClickhouseNative::Client.new(host: tls_host, port: plain_port, secure: true, ssl:) }
        .to raise_error(ClickhouseNative::ConnectionError)
    end

    it "works through the pool, including insert" do
      pool = ClickhouseNative::Pool.new(host: tls_host, port: tls_port, secure: true, ssl:,
                                        pool_size: 2)
      pool.execute("DROP TABLE IF EXISTS tls_spec")
      pool.execute("CREATE TABLE tls_spec (id UInt32, s String) ENGINE = Memory")
      pool.insert("tls_spec", Array.new(500) { |i| { id: i, s: "v#{i}" } })
      expect(pool.query_value("SELECT count() FROM tls_spec")).to eq(500)
    ensure
      pool&.execute("DROP TABLE IF EXISTS tls_spec")
    end

    it "interrupts a running query on Timeout and keeps the pool usable" do
      pool = ClickhouseNative::Pool.new(host: tls_host, port: tls_port, secure: true, ssl:,
                                        pool_size: 1)
      expect { Timeout.timeout(0.5) { pool.query_value("SELECT sleep(3)") } }.to raise_error(Timeout::Error)
      expect(pool.query_value("SELECT 1")).to eq(1)
    end
  end
end
