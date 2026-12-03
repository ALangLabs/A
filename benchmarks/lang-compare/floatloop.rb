N = 20_000_000
acc = 0.5
N.times do |i|
  acc = acc * 1.0000001 + 0.25
  acc -= 1e12 if acc > 1e12
end
puts acc
