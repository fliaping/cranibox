class Cranibox < Formula
  desc "Give your agents hands on every device you own"
  homepage "https://github.com/fliaping/cranibox"
  version "1.3.3"
  license "AGPL-3.0-only"

  on_macos do
    on_arm do
      url "https://github.com/fliaping/cranibox/releases/download/v1.3.3/cranibox-macos-arm64"
      sha256 "acb994ebbebf435bc6a7822c28f0ac320c6e4d47bced2293bfb906f3f8a224e4"
    end
  end

  def install
    bin.install "cranibox-macos-arm64" => "cranibox"
  end

  test do
    assert_match version.to_s, shell_output("#{bin}/cranibox --version")
  end
end
