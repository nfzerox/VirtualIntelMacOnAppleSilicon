cask "virtual-intel-mac" do
  version "2.3.3"
  sha256 "ab9897cbd9ca1ee634af5ebe8b5ecb344f22d5f2b6b718500b0c2b10dfe2ab96"

  url "https://github.com/nfzerox/VirtualIntelMacOnAppleSilicon/releases/download/#{version}/VirtualIntelMac.#{version}.zip"
  name "Virtual Intel Mac"
  desc "Run Intel macOS virtual machines with graphics acceleration"
  homepage "https://github.com/nfzerox/VirtualIntelMacOnAppleSilicon"

  livecheck do
    url :url
    strategy :github_latest
  end

  depends_on macos: :sequoia

  app "Virtual Intel Mac/Virtual Intel Mac.app"
end
