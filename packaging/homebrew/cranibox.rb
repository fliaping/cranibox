class Cranibox < Formula
  desc "Give your agents hands on every device you own"
  homepage "https://github.com/fliaping/cranibox"
  version "1.3.1"
  license "AGPL-3.0-only"

  on_macos do
    on_arm do
      url "https://github.com/fliaping/cranibox/releases/download/v1.3.1/cranibox-macos-arm64"
      sha256 "3f0618f7fbd9a5b65f2b10720ed80aa123d902c7298373764e28b44f94b7f0ab"
    end
  end

  def install
    bin.install "cranibox-macos-arm64" => "cranibox"
  end

  test do
    assert_match version.to_s, shell_output("#{bin}/cranibox --version")
  end
end
