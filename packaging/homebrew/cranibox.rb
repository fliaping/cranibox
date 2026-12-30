class Cranibox < Formula
  desc "Give your agents hands on every device you own"
  homepage "https://github.com/fliaping/cranibox"
  version "1.3.2"
  license "AGPL-3.0-only"

  on_macos do
    on_arm do
      url "https://github.com/fliaping/cranibox/releases/download/v1.3.2/cranibox-macos-arm64"
      sha256 "627be2bf0ea0e0181ad43ff15e660cc08df19abd7721d614fae941085b85b784"
    end
  end

  def install
    bin.install "cranibox-macos-arm64" => "cranibox"
  end

  test do
    assert_match version.to_s, shell_output("#{bin}/cranibox --version")
  end
end
