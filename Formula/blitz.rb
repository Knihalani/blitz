class Blitz < Formula
  desc "Zero-dependency agent-native shell and sub-millisecond code search runtime"
  homepage "https://github.com/Knihalani/blitz"
  license "MIT"
  head "https://github.com/Knihalani/blitz.git", branch: "main"

  def install
    system "make", "all"
    bin.install "bin/blitz"
    bin.install_symlink "blitz" => "blitz-sh"
    %w[q f v o k n u b z w g j t e].each do |cmd|
      bin.install_symlink "blitz" => cmd
    end
  end

  test do
    assert_equal "2", shell_output("#{bin}/blitz-sh -c 'echo -e \"b\\na\\nb\" | sort -u | wc -l'").strip
  end
end
