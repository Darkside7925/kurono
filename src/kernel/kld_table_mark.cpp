// linked only beside the driver table (kld/build/kld_match_table.cpp). a kernel without the table
// starts no wi-fi, touchpad or gpu driver, and the one that is asked to install or swap it can
// tell by this line, see KldAuto::ImageLacksTable.
extern "C" __attribute__((used)) const char kld_table_mark[] = "KURONO-DRIVER-TABLE:yes";
