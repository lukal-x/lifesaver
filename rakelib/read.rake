desc "Read any file as numbered wrapped lines: read[path, first_line, last_line]. HTML is reduced to text."
task :read, [:path, :from, :to] do |t, args|
  path = File.expand_path(args[:path].to_s)
  abort "no such file: #{path}" unless File.file?(path)

  raw = File.binread(path)
  if path =~ /\.html?\z/i
    require "open3"
    out, = Open3.capture2("python3", "-c", <<~PY, path)
      import re, html, sys
      t = open(sys.argv[1], encoding="utf-8", errors="replace").read()
      t = re.sub(r"(?is)<(script|style).*?</\\1>", " ", t)
      t = re.sub(r"(?s)<[^>]+>", " ", t)
      t = html.unescape(t)
      t = re.sub(r"[ \\t]+", " ", t)
      print(t)
    PY
    raw = out
  end

  # NUL-separated data (/proc/self/environ) and stray bytes must not kill the read
  text = raw.dup.force_encoding("UTF-8").scrub("\uFFFD").tr("\0", "\n")

  lines = text.split("\n").flat_map { |l| l.scan(/.{1,100}(?:\s+|$)/m) }.map(&:strip).reject(&:empty?)
  from = [args[:from].to_i, 1].max
  to = args[:to].to_i.zero? ? lines.size : [args[:to].to_i, lines.size].min
  puts "== #{path} lines #{from}-#{to} of #{lines.size} =="
  lines[(from - 1)...to].each_with_index { |l, i| puts format("%4d  %s", from + i, l) }
end
