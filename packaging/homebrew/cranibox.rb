class Cranibox < Formula
  desc "Give your agents hands on every device you own"
  homepage "https://github.com/fliaping/cranibox"
  version "1.3.0"
  license "AGPL-3.0-only"

  on_macos do
    on_arm do
      url "https://github.com/fliaping/cranibox/releases/download/v1.3.0/cranibox-macos-arm64"
      sha256 "1845c9e8795a99877bd06b7db33179ffb9c3f67979ad2c8add6b49ee66750472"
    end
  end

  def install
    bin.install "cranibox-macos-arm64" => "cranibox"
  end

  test do
    assert_match version.to_s, shell_output("#{bin}/cranibox --version")
  end
end
