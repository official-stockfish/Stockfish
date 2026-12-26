#!/bin/bash
# verify perft numbers (positions from https://www.chessprogramming.org/Perft_Results)

exec expect -f - << 'EOF'
set timeout 120
set tests_failed 0

puts "perft testing started"
log_user 0
spawn -noecho ./stockfish

proc run_test {pos depth expected chess960} {
  global spawn_id timeout tests_failed

  puts -nonewline "Testing depth $depth: [string range $pos 0 39]... "
  flush stdout

  if {![info exists spawn_id]} {
    spawn -noecho ./stockfish
  }
  set exit_code 1
  send -- "setoption name UCI_Chess960 value $chess960\nposition $pos\ngo perft $depth\n"
  expect {
    -re {(^|\n)Nodes searched: ([0-9]+)\r*\n} {
      if {$expect_out(2,string) == $expected} {
        puts "OK"
        return
      }
    }
    timeout {
      set failure "TIMEOUT: Expected $expected nodes"
      close
      wait -nowait
      unset spawn_id
    }
    eof {
      set exit_code 2
      set failure "EOF: Stockfish crashed"
      wait
      unset spawn_id
    }
  }

  puts "FAILED (exit code: $exit_code)"
  puts "===== Output for failed test ====="
  if {[info exists expect_out(buffer)]} {
    puts -nonewline $expect_out(buffer)
  }
  if {[info exists failure]} {
    puts $failure
  }
  puts "=================================="
  set tests_failed 1
}

# standard positions

run_test "startpos" 7 3195901860 "false"
run_test "fen r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq -" 5 193690690 "false"
run_test "fen 8/2p5/3p4/KP5r/1R3p1k/8/4P1P1/8 w - -" 7 178633661 "false"
run_test "fen r3k2r/Pppp1ppp/1b3nbN/nP6/BBP1P3/q4N2/Pp1P2PP/R2Q1RK1 w kq - 0 1" 6 706045033 "false"
run_test "fen rnbq1k1r/pp1Pbppp/2p5/8/2B5/8/PPP1NnPP/RNBQK2R w KQ - 1 8" 5 89941194 "false"
run_test "fen r4rk1/1pp1qppp/p1np1n2/2b1p1B1/2B1P1b1/P1NP1N2/1PP1QPPP/R4RK1 w - - 0 10" 5 164075551 "false"
run_test "fen r7/4p3/5p1q/3P4/4pQ2/4pP2/6pp/R3K1kr w Q - 1 3" 5 11609488 "false"

# chess960 positions

run_test "fen rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w AHah - 0 1" 6 119060324 "true"
run_test "fen 1rqbkrbn/1ppppp1p/1n6/p1N3p1/8/2P4P/PP1PPPP1/1RQBKRBN w FBfb - 0 9" 6 191762235 "true"
run_test "fen rbbqn1kr/pp2p1pp/6n1/2pp1p2/2P4P/P7/BP1PPPP1/R1BQNNKR w HAha - 0 9" 6 924181432 "true"
run_test "fen rqbbknr1/1ppp2pp/p5n1/4pp2/P7/1PP5/1Q1PPPPP/R1BBKNRN w GAga - 0 9" 6 308553169 "true"
run_test "fen 4rrb1/1kp3b1/1p1p4/pP1Pn2p/5p2/1PR2P2/2P1NB1P/2KR1B2 w D - 0 21" 6 872323796 "true"
run_test "fen 1rkr3b/1ppn3p/3pB1n1/6q1/R2P4/4N1P1/1P5P/2KRQ1B1 b Dbd - 0 14" 6 2678022813 "true"
run_test "fen qbbnrkr1/p1pppppp/1p4n1/8/2P5/6N1/PPNPPPPP/1BRKBRQ1 b FCge - 1 3" 6 521301336 "true"
run_test "fen rr6/2kpp3/1ppn2p1/p2b1q1p/P4P1P/1PNN2P1/2PP4/1K2R2R b E - 1 20" 2 1438 "true"
run_test "fen rr6/2kpp3/1ppn2p1/p2b1q1p/P4P1P/1PNN2P1/2PP4/1K2RR2 w E - 0 20" 3 37340 "true"
run_test "fen rr6/2kpp3/1ppnb1p1/p2Q1q1p/P4P1P/1PNN2P1/2PP4/1K2RR2 b E - 2 19" 4 2237725 "true"
run_test "fen rr6/2kpp3/1ppnb1p1/p4q1p/P4P1P/1PNN2P1/2PP2Q1/1K2RR2 w E - 1 19" 4 2098209 "true"
run_test "fen rr6/2kpp3/1ppnb1p1/p4q1p/P4P1P/1PNN2P1/2PP2Q1/1K2RR2 w E - 1 19" 5 79014522 "true"
run_test "fen rr6/2kpp3/1ppnb1p1/p4q1p/P4P1P/1PNN2P1/2PP2Q1/1K2RR2 w E - 1 19" 6 2998685421 "true"

if {[info exists spawn_id]} {
  send -- "quit\n"
  expect {
    eof {
      if {[lrange [wait] 2 end] ne {0 0}} {
        set tests_failed 1
      }
    }
    timeout {
      close
      wait -nowait
      set tests_failed 1
    }
  }
}

puts "perft testing completed"
if {$tests_failed} {
  puts "Some tests failed"
}
exit $tests_failed
EOF
