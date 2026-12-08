// Seat account passwords, stored as LSA private data (local secrets "L$MultiseatSeat<N>"),
// readable only by SYSTEM. Set by an elevated administrator (MultiseatService --set-password);
// used only to start the seat's session (sent to termsrv's protocol provider over the pipe).
#pragma once
#include <string>

namespace seatcred {

bool Store(int seat, const std::wstring& password, std::string* error); // empty password = forget
bool Load(int seat, std::wstring& password);                            // false if none stored
bool Has(int seat);
void Wipe(std::wstring& s);                                             // zero before release

} // namespace seatcred
