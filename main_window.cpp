#include "instruction.h"
#include "prog.h"
#include "platform.h"

#include <iostream>
#include <fstream>
#include <vector>
#include <string>
#include <ctime>
#include <sys/stat.h>

using namespace std;

// ---------------------------------------------------------------------
// CLI usage:
//   ./main_window <hammer_count> <aggressor_row> <bank> <trial_num> <csv_path>
//
// Example:
//   ./main_window 500000 1500 0 3 results.csv
// ---------------------------------------------------------------------

struct VictimResult {
    int victim_row;
    int distance;          // -2, -1, +1, +2
    bool flipped;
    int num_bits_flipped;
    vector<int> flip_bit_positions; // bit-level offsets within the row buffer
};

static bool file_exists(const string &path) {
    struct stat buffer;
    return (stat(path.c_str(), &buffer) == 0);
}

static string timestamp_now() {
    time_t t = time(nullptr);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", localtime(&t));
    return string(buf);
}

int main(int argc, char *argv[])
{
    if (argc < 6) {
        cerr << "Usage: " << argv[0]
             << " <hammer_count> <aggressor_row> <bank> <trial_num> <csv_path>" << endl;
        return 1;
    }

    const int hammer_count  = atoi(argv[1]);
    const int aggressor_row = atoi(argv[2]);
    const int bank          = atoi(argv[3]);
    const int trial_num     = atoi(argv[4]);
    const string csv_path   = argv[5];

    // Victim rows: distances -2, -1, +1, +2 from the aggressor.
    // Explicit host-side addresses avoid any register-increment skip logic.
    const vector<int> distances    = {-2, -1, 1, 2};
    vector<int> victim_rows;
    for (int d : distances) victim_rows.push_back(aggressor_row + d);

    SoftMCPlatform platform;
    platform.init();
    platform.reset_fpga();

    Program p;

    const int ROW_ADDRESS_R    = 3;
    const int BANK_ADDRESS_R   = 4;
    const int COLUMN_ADDRESS_R = 5;
    const int DATA_PATTERN_R     = 6;
    const int DATA_PATTERN_INV_R = 7;
    const int HAMMER_COUNTER_R = 10;
    const int HAMMER_COUNT_R   = 11;

    p.add_inst(SMC_LI(bank, BANK_ADDRESS_R));
    p.add_inst(SMC_LI(0, COLUMN_ADDRESS_R));

    // FIX: original code passed raw ints to add_inst() instead of wrapping
    // them in SMC_LI(), which silently produced garbage instructions.
    p.add_inst(SMC_LI(0xFFFFFFFF, DATA_PATTERN_R));
    p.add_inst(SMC_LI(0x00000000, DATA_PATTERN_INV_R));

    // ---- helper (inline, not a real C++ function since we're building
    // an instruction stream) to write a known pattern into a given row ----
    auto write_row = [&](int row_addr, int pattern_reg) {
        p.add_inst(SMC_LI(row_addr, ROW_ADDRESS_R));
        p.add_inst(SMC_LI(0, COLUMN_ADDRESS_R));

        for (int i = 0; i < 16; i++)
            p.add_inst(SMC_LDWD(pattern_reg, i));

        // FIX: removed stray trailing comma that broke SMC_PRE's arg list
        p.add_inst(SMC_PRE(BANK_ADDRESS_R, 0, 1), SMC_NOP(), SMC_NOP(), SMC_NOP());
        p.add_inst(SMC_SLEEP(10));

        p.add_inst(SMC_ACT(BANK_ADDRESS_R, 0, ROW_ADDRESS_R, 0), SMC_NOP(), SMC_NOP(), SMC_NOP());
        p.add_inst(SMC_SLEEP(5));

        for (int i = 0; i < 128; i++) {
            p.add_inst(SMC_WRITE(BANK_ADDRESS_R, 0, COLUMN_ADDRESS_R, 0, 0, 0), SMC_NOP(), SMC_NOP(), SMC_NOP());
            p.add_inst(SMC_ADDI(COLUMN_ADDRESS_R, 8, COLUMN_ADDRESS_R));
        }

        p.add_inst(SMC_SLEEP(5));
        p.add_inst(SMC_PRE(BANK_ADDRESS_R, 0, 0), SMC_NOP(), SMC_NOP(), SMC_NOP());
    };

    // 1) Initialize all four victim rows with the known pattern (0xFF...)
    for (int vrow : victim_rows) {
        write_row(vrow, DATA_PATTERN_R);
    }

    // 2) Initialize the aggressor row with the inverse pattern (0x00...)
    //    so charge disturbance is maximally detectable, then hammer it.
    write_row(aggressor_row, DATA_PATTERN_INV_R);

    p.add_inst(SMC_LI(aggressor_row, ROW_ADDRESS_R));
    p.add_inst(SMC_LI(hammer_count, HAMMER_COUNT_R));
    p.add_inst(SMC_LI(0, HAMMER_COUNTER_R));

    p.add_label("HAMMER_BEGIN");
    p.add_inst(SMC_ACT(BANK_ADDRESS_R, 0, ROW_ADDRESS_R, 0), SMC_NOP(), SMC_NOP(), SMC_NOP());
    p.add_inst(SMC_SLEEP(6));
    p.add_inst(SMC_PRE(BANK_ADDRESS_R, 0, 0), SMC_NOP(), SMC_NOP(), SMC_NOP());
    p.add_inst(SMC_ADDI(HAMMER_COUNTER_R, 1, HAMMER_COUNTER_R));
    p.add_branch(p.BR_TYPE::BL, HAMMER_COUNTER_R, HAMMER_COUNT_R, "HAMMER_BEGIN");

    // 3) Single readback pass over all four victim rows, in the same
    //    fixed order as `victim_rows` / `distances` above, so the host
    //    code can tag each 8KB block with its distance afterward.
    for (int vrow : victim_rows) {
        p.add_inst(SMC_LI(vrow, ROW_ADDRESS_R));
        p.add_inst(SMC_LI(0, COLUMN_ADDRESS_R));

        p.add_inst(SMC_ACT(BANK_ADDRESS_R, 0, ROW_ADDRESS_R, 0), SMC_NOP(), SMC_NOP(), SMC_NOP());
        p.add_inst(SMC_SLEEP(5));

        for (int i = 0; i < 128; i++) {
            p.add_inst(SMC_READ(BANK_ADDRESS_R, 0, COLUMN_ADDRESS_R, 0, 0, 0), SMC_NOP(), SMC_NOP(), SMC_NOP());
            p.add_inst(SMC_ADDI(COLUMN_ADDRESS_R, 8, COLUMN_ADDRESS_R));
        }

        p.add_inst(SMC_SLEEP(5));
        p.add_inst(SMC_PRE(BANK_ADDRESS_R, 0, 0), SMC_NOP(), SMC_NOP(), SMC_NOP());
    }

    p.add_inst(SMC_END());

    platform.execute(p);
    p.pretty_print();

    // ---- Read back and analyze bit flips per victim row ----
    const int ROW_BYTES = 8192; // one row = 8KB, per original code
    char buf[ROW_BYTES];        // FIX: original declared/used "buff" (typo, undeclared)

    vector<VictimResult> results;

    for (size_t idx = 0; idx < victim_rows.size(); idx++) {
        platform.receiveData(buf, ROW_BYTES);

        const unsigned char expected_byte = 0xFF; // victims were written with 0xFF pattern

        VictimResult r;
        r.victim_row = victim_rows[idx];
        r.distance   = distances[idx];
        r.num_bits_flipped = 0;
        r.flipped = false;

        for (int j = 0; j < ROW_BYTES; j++) {
            unsigned char actual = (unsigned char)buf[j];
            if (actual != expected_byte) {
                unsigned char diff = expected_byte ^ actual;
                int bits_in_byte = __builtin_popcount(diff);
                r.num_bits_flipped += bits_in_byte;

                // record individual bit positions (byte*8 + bit offset)
                for (int b = 0; b < 8; b++) {
                    if (diff & (1 << b)) {
                        r.flip_bit_positions.push_back(j * 8 + b);
                    }
                }
            }
        }
        r.flipped = (r.num_bits_flipped > 0);
        results.push_back(r);
    }

    // ---- CSV logging (append-only, header written once) ----
    bool need_header = !file_exists(csv_path);
    ofstream csv(csv_path, ios::app);
    if (!csv.is_open()) {
        cerr << "ERROR: could not open CSV file at " << csv_path << endl;
        return 1;
    }

    if (need_header) {
        csv << "timestamp,aggressor_row,victim_row,distance,bank,trial_num,"
               "hammer_count,flipped,num_bits_flipped,flip_bit_positions\n";
    }

    string ts = timestamp_now();
    for (const auto &r : results) {
        csv << ts << ","
            << aggressor_row << ","
            << r.victim_row << ","
            << r.distance << ","
            << bank << ","
            << trial_num << ","
            << hammer_count << ","
            << (r.flipped ? "1" : "0") << ","
            << r.num_bits_flipped << ",\"";

        for (size_t i = 0; i < r.flip_bit_positions.size(); i++) {
            csv << r.flip_bit_positions[i];
            if (i + 1 < r.flip_bit_positions.size()) csv << ";";
        }
        csv << "\"\n";
    }
    csv.close();

    // Console summary for quick sanity checks during a run
    cout << "=== Trial " << trial_num << " | aggressor row " << aggressor_row
         << " | hammer_count " << hammer_count << " ===" << endl;
    for (const auto &r : results) {
        cout << "  distance " << (r.distance > 0 ? "+" : "") << r.distance
             << " (row " << r.victim_row << "): "
             << r.num_bits_flipped << " bit(s) flipped" << endl;
    }

    return 0;
}
