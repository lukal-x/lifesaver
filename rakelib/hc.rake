desc "Pass through to the herdr terminal CLI: hc[ls], hc[get t3], hc[send t3, text], hc[read t3], hc[run ...]"
task :hc, [:cmd] do |t, args|
  words = args[:cmd].to_s.split(/\s+/).reject(&:empty?)
  abort "usage: rake hc[<hc args>]" if words.empty?
  # stderr onto stdout so a caller without a tty still sees errors
  ok = system("hc", *words, *args.extras, err: $stdout)
  abort "hc exited non-zero" unless ok
end
