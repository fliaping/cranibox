class Cranibox < Formula
  desc "Give your agents hands on every device you own"
  homepage "https://github.com/fliaping/cranibox"
  version "1.2.2"
  license "AGPL-3.0-only"

  on_macos do
    on_arm do
      url "https://github.com/fliaping/cranibox/releases/download/v1.2.2/cranibox-macos-arm64"
      sha256 "67d647bebf4a5394d1a7711b3a394461e982e131a40974e1c093cd4c35a62e8a"
    end
  end

  def install
    bin.install "cranibox-macos-arm64" => "cranibox"
  end

  test do
    assert_match version.to_s, shell_output("#{bin}/cranibox --version")
  end
end
