# frozen_string_literal: true

module ClickhouseNative
  class Error < StandardError; end

  class ConnectionError < Error; end
  class TimeoutError < ConnectionError; end

  # TLS handshake / certificate verification failure, or a read on a TLS
  # socket the peer closed. A ConnectionError so Pool discards and retries.
  class TLSError < ConnectionError; end

  # secure: true / ssl: requested on a gem built without OpenSSL.
  class TLSUnavailableError < Error; end

  class ProtocolError < Error; end

  class ServerError < Error
    attr_reader :server_code, :server_name, :server_stacktrace

    def initialize(message, code: nil, name: nil, stacktrace: nil)
      super(message)
      @server_code = code
      @server_name = name
      @server_stacktrace = stacktrace
    end
  end

  class EncoderError < Error; end
  class DecoderError < Error; end
  class UnsupportedTypeError < DecoderError; end
end
