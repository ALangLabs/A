N = 50_000_000
M = 1_000_000_007
s = 0
N.times do |i|
  s = (s * 3 + i) % M
end
puts s
