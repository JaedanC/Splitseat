// Seat account passwords, stored as LSA private data (local secrets "L$MultiseatSeat<N>"),
// readable only by SYSTEM. Set from the frontend (after Windows accepted the password) or by
// an elevated administrator (MultiseatService --set-password); used only to start the seat's
// session (sent to termsrv's protocol provider over the pipe).
//
// The secret holds the account it belongs to as well ("MSV2\n<account>\n<password>"), so a
// seat whose account changes does not sign in with another account's password. Secrets from
// older builds hold only the password (account unknown).
#pragma once
#include <string>

namespace seatcred {

// Empty password = forget.
bool Store(int seat, const std::wstring& account, const std::wstring& password, std::string* error);
// False if none stored. account: the account it was stored for ("" = unknown, older build).
bool Load(int seat, std::wstring& password, std::wstring* account = nullptr);
bool Has(int seat);
// A password is stored for this seat and was stored for 'account' (or for an unknown account).
bool HasFor(int seat, const std::string& account);
bool SameAccount(const std::wstring& a, const std::wstring& b); // "PC\user", ".\user", "user": compares the user part
void Wipe(std::wstring& s);                                     // zero before release

} // namespace seatcred
