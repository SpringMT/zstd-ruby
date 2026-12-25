require "spec_helper"
require 'zstd-ruby'
require 'securerandom'

RSpec.describe Zstd do
  let(:user_json) do
    File.read("#{__dir__}/user_springmt.json")
  end

  it "has a version number" do
    expect(Zstd::VERSION).not_to be nil
  end

  describe 'zstd_version' do
    it 'should work' do
      expect(Zstd.zstd_version).to eq(10600)
    end
  end

  describe 'compress' do
    it 'should work' do
      compressed = Zstd.compress(user_json)
      expect(compressed).to be_a(String)
      expect(compressed).to_not eq(user_json)
    end

    it 'should support compression keyward args levels' do
      compressed = Zstd.compress(user_json, level: 1)
      compressed_default = Zstd.compress(user_json)
      expect(compressed).to be_a(String)
      expect(compressed).to_not eq(user_json)
      expect(compressed).to_not eq(compressed_default)
      expect(compressed_default.length).to be < compressed.length
    end

    it 'should compress large bytes' do
      large_string = Random.bytes((1<<17) + 15)
      compressed = Zstd.compress(large_string)
      expect(Zstd.decompress(compressed)).to eq(large_string)
    end

    it 'should raise exception with unsupported object' do
      expect { Zstd.compress(Object.new) }.to raise_error(TypeError)
    end

    class DummyForCompress
      def to_str
        'abc'
      end
    end

    it 'should convert object implicitly' do
      compressed = Zstd.compress(DummyForCompress.new)
      expect(compressed).to be_a(String)
      decompressed = Zstd.decompress(compressed)
      expect(decompressed).to eq('abc')
    end

    # Each of these raises after the ZSTD_CCtx has been created. The assertions
    # pin the behaviour; `rake spec:valgrind` is what catches a leaked context.
    context 'when it raises after creating the compression context' do
      it 'raises ArgumentError for an unknown keyword' do
        expect { Zstd.compress('abc', unknown: 1) }.to raise_error(ArgumentError)
      end

      it 'raises RangeError for a level that does not fit in an int' do
        expect { Zstd.compress('abc', level: 2**40) }.to raise_error(RangeError)
      end

      it 'raises ArgumentError for a dict: that is neither a CDict nor a String' do
        expect { Zstd.compress('abc', dict: 123) }.to raise_error(ArgumentError)
      end

      it 'can be interrupted by Thread#raise while compressing' do
        interrupt = Class.new(StandardError)
        input = Random.new(42).bytes(1024 * 1024)
        started = Queue.new
        proceed = Queue.new
        returned = false

        # The interrupt is queued before Zstd.compress starts and held back
        # until a blocking call, so it is delivered when zstd_compress
        # reacquires the GVL. Nothing here depends on timing: under Valgrind
        # the main thread can be starved for the whole compression.
        thread = Thread.new do
          Thread.handle_interrupt(interrupt => :never) do
            started.push(true)
            proceed.pop
            Thread.handle_interrupt(interrupt => :on_blocking) do
              Zstd.compress(input)
              returned = true
            end
          end
        end
        thread.report_on_exception = false
        started.pop
        thread.raise(interrupt)
        proceed.push(true)

        expect { thread.join }.to raise_error(interrupt)
        expect(returned).to be false
      end
    end
  end

  describe 'decompress' do
    it 'should work' do
      # bounbdary is 128 bytes
      str = SecureRandom.hex(150)
      compressed = Zstd.compress(str)
      decompressed = Zstd.decompress(compressed)
      expect(decompressed).to eq(str)
    end

    it 'should work for empty strings' do
      compressed = Zstd.compress('')
      expect(compressed.bytesize).to eq(9)
      decompressed = Zstd.decompress(compressed)
      expect(decompressed).to eq('')
    end

    it 'should work for non-ascii string' do
      compressed = Zstd.compress('あああ')
      expect(compressed.bytesize).to eq(18)
      decompressed = Zstd.decompress(compressed)
      expect(decompressed.force_encoding('UTF-8')).to eq('あああ')
    end

    it 'should work hash equal streaming compress' do
      simple_compressed = Zstd.compress('あ')
      stream = Zstd::StreamingCompress.new
      stream << "あ"
      streaming_compressed = stream.finish
      expect(Zstd.decompress(simple_compressed).force_encoding('UTF-8').hash).to eq(Zstd.decompress(streaming_compressed).force_encoding('UTF-8').hash)
    end

    it 'shoud work with large streaming compress data' do
      large_strings = Random.bytes(1<<16)
      stream = Zstd::StreamingCompress.new
      res = stream.compress(large_strings)
      res << stream.flush
      res << stream.compress(large_strings)
      res << stream.compress(large_strings)
      res << stream.finish
      expect(Zstd.decompress(res)).to eq(large_strings * 3)
    end

    it 'should decompress concatenated frames' do
      a = Zstd.compress("Hello, ")
      b = Zstd.compress("World!")
      expect(Zstd.decompress(a + b)).to eq("Hello, World!")
    end

    it 'should decompress three or more concatenated frames' do
      a = Zstd.compress("Hello, ")
      b = Zstd.compress("World!")
      c = Zstd.compress("!!!")
      expect(Zstd.decompress(a + b + c)).to eq("Hello, World!!!!")
    end

    it 'should raise exception with unsupported object' do
      expect { Zstd.decompress(Object.new) }.to raise_error(TypeError)
    end

    it 'should raise (not hang) on a truncated frame' do
      full = Zstd.compress('a' * 2000)
      [
        "\x28\xB5\x2F\xFD".b, # bare zstd magic, no body
        full.byteslice(0, 5),
        full.byteslice(0, 6),
        full.byteslice(0, full.bytesize / 2),
      ].each do |truncated|
        expect { Zstd.decompress(truncated) }.to raise_error(RuntimeError)
      end
    end

    # These two walk the paths that used to leak the ZSTD_DCtx. Nothing here
    # asserts the leak itself -- Valgrind or ASan on these examples reports it.
    it 'should raise when a frame body fails to decode' do
      # A valid frame header, so libzstd allocates its buffers from it, followed
      # by a truncated body.
      good = Zstd.compress(user_json * 50)
      broken = good.byteslice(0, good.bytesize / 2) + ("\x00" * 32)

      expect { Zstd.decompress(broken) }.to raise_error(RuntimeError)
    end

    it 'should raise when the dict argument is rejected' do
      expect { Zstd.decompress(Zstd.compress('abc'), dict: 123) }.to raise_error(ArgumentError)
    end

    class DummyForDecompress
      def to_str
        Zstd.compress('abc')
      end
    end

    it 'should convert object implicitly' do
      expect(Zstd.decompress(DummyForDecompress.new)).to eq('abc')
    end
  end

  if Gem::Version.new(RUBY_VERSION) >= Gem::Version.new('3.0.0')
    describe 'Ractor' do
      it 'should be supported' do
        r = Ractor.new { Zstd.compress('abc') }
        # Ractor#take was replaced at Ruby 3.5.
        # https://bugs.ruby-lang.org/issues/21262
        result = r.respond_to?(:take) ? r.take : r.value

        expect(Zstd.decompress(result)).to eq('abc')
      end
    end
  end
end
